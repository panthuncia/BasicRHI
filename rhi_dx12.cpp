#include "rhi_dx12.h"
#include "rhi_memcheck.h"
#include "rhi_interop_dx12.h"
// No ATL (atlbase.h): clang-cl cross toolchains lack it. ComPtr is WRL's, from rhi_dx12.h.
#include <d3d12sdklayers.h>   // ID3D12DebugDevice + D3D12_RLDO_*
#include <initguid.h>   // defines INITGUID
#include <dxgidebug.h>  // DXGI live object reporting
#include <debugapi.h>   // OutputDebugStringA
#include <chrono>
#include <format>
#include <set>
#include <thread>

#if BASICRHI_ENABLE_STREAMLINE
#include <sl.h>
#include <sl_consts.h>
#include <sl_core_api.h>
#include <sl_security.h>
#endif
#if BASICRHI_ENABLE_RESHAPE
#include <Message/MessageStream.h>
#include <Backends/DX12/Layer.h>
#include <Backend/Environment.h>
#include <Backend/EnvironmentInfo.h>
#include <Backend/StartupContainer.h>
#include <Bridge/IBridge.h>
#include <Bridge/IBridgeListener.h>
#include <Bridge/Log/LogSeverity.h>
#include <Common/ComRef.h>
#include <Message/IMessageStorage.h>
#include <Schemas/Config.h>
#include <Schemas/Diagnostic.h>
#include <Schemas/Feature.h>
#include <Schemas/Instrumentation.h>
#include <Schemas/Log.h>
#include <Schemas/Object.h>
#include <Schemas/PDB.h>
#include <Schemas/PipelineMetadata.h>
#include <Schemas/SGUID.h>
#include <Schemas/ShaderMetadata.h>
#include <Schemas/Features/Descriptor.h>
#include <Schemas/Features/ResourceBounds.h>
#include <Backends/DX12/States/PipelineState.h>
#include <Backends/DX12/States/ShaderState.h>
#endif
#include <string>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <future>
#include <deque>
#include <map>
#include <queue>
#include <cstring>
#include <charconv>
#include <new>
#include <atomic>

#if BASICRHI_ENABLE_TRACY_GPU_PROFILING || BASICRHI_ENABLE_TRACY_CPU_PROFILING
#include <tracy/Tracy.hpp>
#else
#define ZoneScopedN(name) ((void)0)
#define ZoneValue(value) ((void)0)
#define ZoneText(text, size) ((void)0)
#endif
#if BASICRHI_ENABLE_TRACY_GPU_PROFILING
// Tracy's D3D12 context does not expose the query allocator used by its zone
// helper. BasicRHI needs that allocator so timestamp recording can remain
// parallel while zone metadata is deferred until queue submission order is
// known. Keep this narrowly scoped to Tracy's backend header.
#define private public
#define class struct
#include <tracy/TracyD3D12.hpp>
#undef class
#undef private
#endif

#include "rhi_dx12_casting.h"
#include "rhi_debug_internal.h"


#define VERIFY(expr) if (FAILED(expr)) { spdlog::error("Validation error!"); }

namespace rhi {
	namespace {
		constexpr uint32_t kLiveSites = static_cast<uint32_t>(LiveMemorySite::Count);
		constexpr uint32_t kLiveKinds = static_cast<uint32_t>(LiveMemoryKind::Count);
		std::atomic<uint64_t> g_dx12LiveBytes[kLiveSites][kLiveKinds]{};
		std::atomic<uint64_t> g_dx12LiveCount[kLiveSites][kLiveKinds]{};

	#if BASICRHI_ENABLE_STREAMLINE
		// Streamline's functions, from the interposer module that the host loaded or that InitSL loaded. Nothing links against
		// it, so a process without the DLL starts. Set before the device that uses them is made.
		struct Dx12StreamlineApi {
			PFun_slInit* init = nullptr;
			PFun_slShutdown* shutdown = nullptr;
			PFun_slSetD3DDevice* setD3DDevice = nullptr;
			PFun_slUpgradeInterface* upgradeInterface = nullptr;
			PFun_slGetNativeInterface* getNativeInterface = nullptr;

			// False when the module lacks a function a device needs. A host calls slInit and slShutdown itself.
			bool Resolve(HMODULE module) noexcept {
				if (!module) return false;
				init = reinterpret_cast<PFun_slInit*>(GetProcAddress(module, "slInit"));
				shutdown = reinterpret_cast<PFun_slShutdown*>(GetProcAddress(module, "slShutdown"));
				setD3DDevice = reinterpret_cast<PFun_slSetD3DDevice*>(GetProcAddress(module, "slSetD3DDevice"));
				upgradeInterface = reinterpret_cast<PFun_slUpgradeInterface*>(GetProcAddress(module, "slUpgradeInterface"));
				getNativeInterface = reinterpret_cast<PFun_slGetNativeInterface*>(GetProcAddress(module, "slGetNativeInterface"));
				return setD3DDevice && upgradeInterface && getNativeInterface;
			}
		};
		Dx12StreamlineApi g_dx12Streamline;
	#endif
	}

	std::shared_ptr<void> Dx12TrackLive(uint32_t site, uint32_t kind, uint64_t bytes) {
		if (site >= kLiveSites || kind >= kLiveKinds || bytes == 0) return {};
		g_dx12LiveBytes[site][kind].fetch_add(bytes, std::memory_order_relaxed);
		g_dx12LiveCount[site][kind].fetch_add(1, std::memory_order_relaxed);
		// The pointer only carries the deleter: the last copy's release takes the bytes off.
		return std::shared_ptr<void>(reinterpret_cast<void*>(uintptr_t{ 1 }), [site, kind, bytes](void*) {
			g_dx12LiveBytes[site][kind].fetch_sub(bytes, std::memory_order_relaxed);
			g_dx12LiveCount[site][kind].fetch_sub(1, std::memory_order_relaxed);
		});
	}

	// The memory a resource takes, sized with the castable formats it was created with. 0 when the device gives no size.
	static uint64_t Dx12AllocationBytes(ID3D12Device10* device, const D3D12_RESOURCE_DESC1& desc, const std::vector<DXGI_FORMAT>& castableFormats) noexcept {
		uint64_t bytes = UINT64_MAX;
		Microsoft::WRL::ComPtr<ID3D12Device12> device12;
		if (castableFormats.empty()) {
			bytes = device->GetResourceAllocationInfo2(0, 1, &desc, nullptr).SizeInBytes;
		} else if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&device12)))) {
			const UINT32 count = static_cast<UINT32>(castableFormats.size());
			const DXGI_FORMAT* list = castableFormats.data();
			bytes = device12->GetResourceAllocationInfo3(0, 1, &desc, &count, &list, nullptr).SizeInBytes;
		}
		return bytes != UINT64_MAX ? bytes : 0;
	}
	static uint64_t Dx12TextureBytes(ID3D12Device10* device, ID3D12Resource* texture, const std::vector<DXGI_FORMAT>& castableFormats) noexcept {
		Microsoft::WRL::ComPtr<ID3D12Resource2> resource2;
		return SUCCEEDED(texture->QueryInterface(IID_PPV_ARGS(&resource2))) ? Dx12AllocationBytes(device, resource2->GetDesc1(), castableFormats) : 0;
	}

	// A Tracy message per heap or committed resource made or released: "mem <alloc|free> dx12 <site> <bytes> <name>". Scripts
	// read messages (tracy-csvexport -m); the CSV export has no zone text.
	static void Dx12NoteMemoryEvent([[maybe_unused]] const char* op, [[maybe_unused]] const char* site, [[maybe_unused]] uint64_t bytes,
		[[maybe_unused]] const char* name) noexcept {
#if defined(TRACY_ENABLE) && (BASICRHI_ENABLE_TRACY_GPU_PROFILING || BASICRHI_ENABLE_TRACY_CPU_PROFILING)
		if (!TracyIsConnected) return;
		char text[256];
		const int length = std::snprintf(text, sizeof(text), "mem %s dx12 %s %llu %s", op, site, static_cast<unsigned long long>(bytes), name ? name : "");
		if (length > 0) TracyMessage(text, (std::min)(static_cast<size_t>(length), sizeof(text) - 1));
#endif
	}

	uint32_t Dx12LiveKind(const D3D12_HEAP_PROPERTIES& props) noexcept {
		switch (props.Type) {
		case D3D12_HEAP_TYPE_DEFAULT: return static_cast<uint32_t>(LiveMemoryKind::DeviceLocal);
		case D3D12_HEAP_TYPE_GPU_UPLOAD: return static_cast<uint32_t>(LiveMemoryKind::DeviceLocalHostVisible);
		case D3D12_HEAP_TYPE_CUSTOM:
			if (props.MemoryPoolPreference == D3D12_MEMORY_POOL_L0) return static_cast<uint32_t>(LiveMemoryKind::System);
			return static_cast<uint32_t>(props.CPUPageProperty == D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE ? LiveMemoryKind::DeviceLocal : LiveMemoryKind::DeviceLocalHostVisible);
		default: return static_cast<uint32_t>(LiveMemoryKind::System);  // upload and readback
		}
	}

	// Packed buffers. A placed buffer needs 64 KiB alignment on D3D12 (without tight alignment), so a buffer of a few KiB took
	// 64 KiB. A small buffer is instead a byte range of a buffer that covers its whole heap, as a VkBuffer binds at a small offset
	// in a shared block on Vulkan. The allocator places it like any other resource, at the alignment reported here.
	namespace {
		// Larger buffers keep a resource of their own: the 64 KiB rounding costs them little, and their barriers and residency stay
		// their own.
		constexpr uint64_t kPackedBufferMaxBytes = 256ull * 1024;
		// Covers constant buffer views (256), texture copy footprints (512) and the structured strides that divide it.
		constexpr uint64_t kPackedBufferAlignment = 512;

		/** @brief Whether a buffer made from this description is packed when placed. Committed buffers never are. */
		bool Dx12Packs(const ResourceDesc& d) noexcept {
			constexpr uint32_t shared = static_cast<uint32_t>(HeapFlags::Shared) | static_cast<uint32_t>(HeapFlags::SharedCrossAdapter);
			return d.type == ResourceType::Buffer && d.buffer.sizeBytes != 0 && d.buffer.sizeBytes <= kPackedBufferMaxBytes &&
				(static_cast<uint32_t>(d.resourceFlags) & ~static_cast<uint32_t>(RF_AllowUnorderedAccess)) == 0 &&
				(static_cast<uint32_t>(d.heapFlags) & shared) == 0 && d.castableFormats.size == 0;
		}
	}
	namespace {
		static void Dx12PollReShapeMessages(Dx12Device* impl) noexcept;
		static Result Dx12RefreshReShapeFeatures(Dx12Device* impl) noexcept;
		static void Dx12EnsureReShapeFeatureList(Dx12Device* impl) noexcept;
		static void Dx12EnsureReShapePipelineInventory(Dx12Device* impl) noexcept;
		static bool Dx12InitializeReShapeRuntime(Dx12Device* impl, const DeviceCreateInfo& ci) noexcept;
		static void Dx12ShutdownReShapeRuntime(Dx12Device* impl) noexcept;
		static void Dx12DestroyTracyGpuContext(Dx12QueueState& queueState) noexcept;
	}
	#if BASICRHI_ENABLE_RESHAPE
	namespace {
		struct Dx12ReShapeRuntime final : ReShapeBackendRuntimeAdapter {
			HMODULE module{ nullptr };
			PFN_D3D12_CREATE_DEVICE_GPUOPEN createDeviceGPUOpen{ nullptr };
			::Backend::Environment environment;
			ComRef<IBridge> bridge{ nullptr };
			ComRef<IBridgeListener> bridgeTap{ nullptr };
			std::mutex capturedStreamMutex;
			std::deque<MessageStream> capturedStreams;

			void RegisterBridgeTap() noexcept {
				if (!bridge || !bridgeTap) {
					return;
				}

				bridge->Register(bridgeTap);
				bridge->Register(LogMessage::kID, bridgeTap);
				bridge->Register(ShaderCodeMessage::kID, bridgeTap);
				bridge->Register(ShaderCodeFileMessage::kID, bridgeTap);
				bridge->Register(ShaderSourceMappingMessage::kID, bridgeTap);
				bridge->Register(ExecutionStackTraceMessage::kID, bridgeTap);
				bridge->Register(DescriptorMismatchMessage::kID, bridgeTap);
				bridge->Register(ResourceIndexOutOfBoundsMessage::kID, bridgeTap);
			}

			void DeregisterBridgeTap() noexcept {
				if (!bridge || !bridgeTap) {
					return;
				}

				bridge->Deregister(ResourceIndexOutOfBoundsMessage::kID, bridgeTap);
				bridge->Deregister(DescriptorMismatchMessage::kID, bridgeTap);
				bridge->Deregister(ExecutionStackTraceMessage::kID, bridgeTap);
				bridge->Deregister(ShaderSourceMappingMessage::kID, bridgeTap);
				bridge->Deregister(ShaderCodeFileMessage::kID, bridgeTap);
				bridge->Deregister(ShaderCodeMessage::kID, bridgeTap);
				bridge->Deregister(LogMessage::kID, bridgeTap);
				bridge->Deregister(bridgeTap);
				bridgeTap.Release();
			}

			Result CommitMessages(MessageStream& stream) noexcept override {
				if (!bridge) {
					return Result::Unsupported;
				}

				IMessageStorage* storage = bridge->GetOutput();
				if (!storage) {
					return Result::Failed;
				}

				storage->AddStreamAndSwap(stream);
				bridge->Commit();
				return Result::Ok;
			}

			bool TryDequeueCapturedStream(MessageStream& stream) noexcept override {
				std::lock_guard guard(capturedStreamMutex);
				if (capturedStreams.empty()) {
					return false;
				}

				stream = std::move(capturedStreams.front());
				capturedStreams.pop_front();
				return true;
			}

			uint32_t QueryOutputStreamCount() noexcept override {
				if (!bridge) {
					return 0;
				}

				IMessageStorage* storage = bridge->GetOutput();
				if (!storage) {
					return 0;
				}

				uint32_t streamCount = 0;
				storage->ConsumeStreams(&streamCount, nullptr);
				return streamCount;
			}

			uint32_t ConsumeOutputStreams(MessageStream* streams, uint32_t capacity) noexcept override {
				if (!bridge || !streams || capacity == 0) {
					return 0;
				}

				IMessageStorage* storage = bridge->GetOutput();
				if (!storage) {
					return 0;
				}

				uint32_t streamCount = capacity;
				storage->ConsumeStreams(&streamCount, streams);
				return streamCount;
			}

			void FreeOutputStream(MessageStream& stream) noexcept override {
				if (!bridge) {
					return;
				}

				if (IMessageStorage* storage = bridge->GetOutput()) {
					storage->Free(stream);
				}
			}
		};

		struct Dx12ReShapeBridgeTap final : IBridgeListener {
			explicit Dx12ReShapeBridgeTap(Dx12ReShapeRuntime* runtime) noexcept
				: runtime(runtime) {
				address = this;
			}

			void Handle(const MessageStream* streams, uint32_t count) override {
				if (!runtime || !streams || count == 0) {
					return;
				}

				std::lock_guard guard(runtime->capturedStreamMutex);
				for (uint32_t index = 0; index < count; ++index) {
					runtime->capturedStreams.push_back(streams[index]);
				}
			}

			Dx12ReShapeRuntime* runtime = nullptr;
		};

		static Dx12ReShapeRuntime* Dx12GetReShapeRuntime(Dx12Device* impl) noexcept;

		static void Dx12BuildDefaultInstrumentationSpecialization(MessageStream& out) noexcept;

		static std::wstring Dx12GetExecutableDirectory() noexcept {
			wchar_t buffer[MAX_PATH] = {};
			const DWORD length = GetModuleFileNameW(nullptr, buffer, MAX_PATH);
			if (!length || length >= MAX_PATH) {
				return {};
			}

			std::wstring path(buffer, length);
			const size_t separator = path.find_last_of(L"\\/");
			if (separator == std::wstring::npos) {
				return {};
			}

			path.resize(separator);
			return path;
		}

		static HMODULE Dx12LoadReShapeLayerModule() noexcept {
			const std::wstring executableDirectory = Dx12GetExecutableDirectory();
			if (executableDirectory.empty()) {
				return nullptr;
			}

			const std::wstring modulePath = executableDirectory + L"\\GRS.Backends.DX12.Layer.dll";
			return LoadLibraryW(modulePath.c_str());
		}

		static void Dx12AppendUniqueExistingDirectory(std::vector<std::string>& directories, const std::filesystem::path& candidate) {
			std::error_code error;
			if (candidate.empty() || !std::filesystem::exists(candidate, error) || !std::filesystem::is_directory(candidate, error)) {
				return;
			}

			std::string normalized;
			try {
				normalized = candidate.lexically_normal().string();
			}
			catch (const std::system_error&) {
				return;  // GPU-Reshape opens these as ANSI paths, and the code page does not hold this one.
			}
			if (normalized.empty()) {
				return;
			}

			auto equalsIgnoreCase = [&](const std::string& existing) {
				return existing.size() == normalized.size()
					&& std::equal(existing.begin(), existing.end(), normalized.begin(), [](char left, char right) {
						return std::tolower(static_cast<unsigned char>(left)) == std::tolower(static_cast<unsigned char>(right));
					});
			};

			if (std::find_if(directories.begin(), directories.end(), equalsIgnoreCase) == directories.end()) {
				directories.push_back(normalized);
			}
		}
	}
	#endif

	namespace {
		#if BASICRHI_ENABLE_RESHAPE
		static void Dx12EnsureReShapePipelineInventory(Dx12Device* impl) noexcept {
			auto* runtime = Dx12GetReShapeRuntime(impl);
			if (!impl || !runtime || !runtime->bridge) {
				return;
			}

			{
				std::lock_guard guard(impl->debugInstrumentation.mutex);
				if (!impl->debugInstrumentation.state.active) {
					return;
				}
				impl->debugInstrumentation.pipelineInventoryRefreshRequested = true;
			}
		}
		#else
		static void Dx12EnsureReShapePipelineInventory(Dx12Device* impl) noexcept {
			(void)impl;
		}
		#endif

		#if BASICRHI_ENABLE_RESHAPE
		static uint64_t Dx12HashBytesStable(const void* data, uint32_t size) noexcept {
			const uint8_t* bytes = static_cast<const uint8_t*>(data);
			uint64_t hash = 14695981039346656037ull;
			for (uint32_t index = 0; index < size; ++index) {
				hash ^= bytes[index];
				hash *= 1099511628211ull;
			}
			hash ^= static_cast<uint64_t>(size);
			hash *= 1099511628211ull;
			return hash;
		}

		static Dx12LocalShaderBlobKey Dx12MakeLocalShaderBlobKey(const ShaderBinary& bytecode) noexcept {
			Dx12LocalShaderBlobKey key{};
			key.bytecodeLength = bytecode.size;
			if (bytecode.data && bytecode.size != 0) {
				key.hash = Dx12HashBytesStable(bytecode.data, bytecode.size);
			}
			return key;
		}

		static void Dx12TrackLocalShaderEntryPoint(Dx12Device* impl, const SubobjShader& shader) noexcept {
			if (!impl || !shader.bytecode.data || shader.bytecode.size == 0 || shader.entryPoint.empty()) {
				return;
			}

			const Dx12LocalShaderBlobKey blobKey = Dx12MakeLocalShaderBlobKey(shader.bytecode);

			std::lock_guard guard(impl->debugInstrumentation.mutex);
			auto [it, inserted] = impl->debugInstrumentation.localShaderMetadataByBlobKey.try_emplace(
				blobKey,
				Dx12LocalShaderEntryPointMetadata{
					.stage = shader.stage,
					.entryPoint = shader.entryPoint,
				});
			if (inserted) {
				impl->debugInstrumentation.localShaderDiscoveryOrder.push_back(blobKey);
				return;
			}

			if (it->second.entryPoint.empty()) {
				it->second.stage = shader.stage;
				it->second.entryPoint = shader.entryPoint;
			}
		}

		static bool Dx12ApplyLocalShaderEntryPointFallbackUnlocked(
			Dx12DebugInstrumentationSession& session,
			uint64_t shaderUid,
			Dx12ShaderIssueMetadata& metadata) {
			if (!metadata.entryPoint.empty()) {
				return true;
			}

			auto blobKeyIt = session.localShaderBlobKeyByShaderUid.find(shaderUid);
			if (blobKeyIt == session.localShaderBlobKeyByShaderUid.end()) {
				return false;
			}

			auto localIt = session.localShaderMetadataByBlobKey.find(blobKeyIt->second);
			if (localIt == session.localShaderMetadataByBlobKey.end() || localIt->second.entryPoint.empty()) {
				return false;
			}

			metadata.entryPoint = localIt->second.entryPoint;
			session.issuesDirty = true;
			return true;
		}

		static void Dx12BindShaderUidToLocalBlobUnlocked(
			Dx12DebugInstrumentationSession& session,
			uint32_t linearIndex,
			uint64_t shaderUid) {
			if (session.shaderOrder.size() <= linearIndex) {
				session.shaderOrder.resize(static_cast<size_t>(linearIndex) + 1u, 0);
			}
			session.shaderOrder[linearIndex] = shaderUid;

			if (linearIndex >= session.localShaderDiscoveryOrder.size()) {
				return;
			}

			const Dx12LocalShaderBlobKey& blobKey = session.localShaderDiscoveryOrder[linearIndex];
			session.localShaderBlobKeyByShaderUid[shaderUid] = blobKey;
			Dx12ShaderIssueMetadata& metadata = session.shaderMetadata[shaderUid];
			Dx12ApplyLocalShaderEntryPointFallbackUnlocked(session, shaderUid, metadata);
		}

		static void Dx12ObserveBoundShaderStateUnlocked(
			Dx12DebugInstrumentationSession& session,
			const ::ShaderState* shaderState) {
			if (!shaderState || shaderState->uid == 0 || shaderState->uid == ~0ull) {
				return;
			}

			ShaderBinary shaderBinary{};
			shaderBinary.data = shaderState->byteCode.pShaderBytecode;
			shaderBinary.size = static_cast<uint32_t>(shaderState->byteCode.BytecodeLength);
			if (!shaderBinary.data || shaderBinary.size == 0) {
				return;
			}

			const Dx12LocalShaderBlobKey blobKey = Dx12MakeLocalShaderBlobKey(shaderBinary);
			session.localShaderBlobKeyByShaderUid[shaderState->uid] = blobKey;

			Dx12ShaderIssueMetadata& metadata = session.shaderMetadata[shaderState->uid];
			Dx12ApplyLocalShaderEntryPointFallbackUnlocked(session, shaderState->uid, metadata);
		}

		static void Dx12ObserveBoundPipelineShadersUnlocked(
			Dx12DebugInstrumentationSession& session,
			const ::PipelineState* pipelineState) {
			if (!pipelineState) {
				return;
			}

			switch (pipelineState->type) {
			case PipelineType::Graphics: {
				auto* graphicsPipelineState = static_cast<const ::GraphicsPipelineState*>(pipelineState);
				Dx12ObserveBoundShaderStateUnlocked(session, graphicsPipelineState->vs);
				Dx12ObserveBoundShaderStateUnlocked(session, graphicsPipelineState->hs);
				Dx12ObserveBoundShaderStateUnlocked(session, graphicsPipelineState->ds);
				Dx12ObserveBoundShaderStateUnlocked(session, graphicsPipelineState->gs);
				Dx12ObserveBoundShaderStateUnlocked(session, graphicsPipelineState->ps);
				Dx12ObserveBoundShaderStateUnlocked(session, graphicsPipelineState->as);
				Dx12ObserveBoundShaderStateUnlocked(session, graphicsPipelineState->ms);
				break;
			}
			case PipelineType::Compute: {
				auto* computePipelineState = static_cast<const ::ComputePipelineState*>(pipelineState);
				Dx12ObserveBoundShaderStateUnlocked(session, computePipelineState->cs);
				break;
			}
			default:
				break;
			}
		}
		#else
		static void Dx12TrackLocalShaderEntryPoint(Dx12Device* impl, const SubobjShader& shader) noexcept {
			(void)impl;
			(void)shader;
		}
		#endif
	}

	// ---- DRED (Device Removed Extended Data) support ----

	static ID3D12Device* g_dredDevice = nullptr;
	// The device's state, for the submit log's indirect commands in the DRED report (Dx12LogQueueIndirects).
	static Dx12Device* g_dredImpl = nullptr;
	static void (*g_logQueueIndirects)(Dx12Device* impl) noexcept = nullptr;
	// The passes the crash markers found unfinished at a removal: the submit log's report shows their indirect commands whatever they hold.
	static std::vector<std::string> g_stoppedPasses;
	// Device removal is observed from several queue/device polling paths. Keep
	// the report single-writer so concurrent threads cannot interleave copies.
	static std::atomic_uint32_t g_dredReportState{ 0 }; // 0=ready, 1=writing, 2=written

	// ---- Crash markers (Dx12CrashMarkers) ----

	/** @brief Makes the device's marker buffer once, in system memory the CPU reads back (a custom heap, write-back, L0). */
	static bool Dx12EnsureCrashMarkers(Dx12Device& a_impl) noexcept {
		auto& markers = a_impl.crashMarkers;
		std::call_once(markers.created, [&] {
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_CUSTOM;
			heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
			heap.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = Dx12CrashMarkers::kSlots * 2 * sizeof(uint32_t);
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
			if (FAILED(a_impl.pNativeDevice->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&buffer)))) {
				spdlog::warn("D3D12 crash markers: the marker buffer could not be made; markers are off");
				return;
			}
			void* mapped = nullptr;
			if (FAILED(buffer->Map(0, nullptr, &mapped)) || !mapped) {
				spdlog::warn("D3D12 crash markers: the marker buffer could not be mapped; markers are off");
				return;
			}
			std::memset(mapped, 0, static_cast<size_t>(desc.Width));
			buffer->SetName(L"BasicRHI crash markers");
			try {
				const std::lock_guard lock(markers.mutex);
				markers.slots.resize(Dx12CrashMarkers::kSlots);
				for (uint32_t slot = 0; slot < Dx12CrashMarkers::kSlots; ++slot)
					markers.freeSlots.push_back(slot);
			} catch (...) {
				spdlog::warn("D3D12 crash markers: no memory for the slots; markers are off");
				return;
			}
			markers.buffer = buffer;
			markers.gpu = buffer->GetGPUVirtualAddress();
			markers.mapped = static_cast<volatile uint32_t*>(mapped);
			spdlog::info("D3D12 crash markers on: {} recording slots", Dx12CrashMarkers::kSlots);
		});
		return markers.mapped != nullptr;
	}

	/** @brief The list's recording no longer submits (caller holds the mutex): its slot goes to the back of the free slots. */
	static void Dx12FreeCrashMarkerSlot(Dx12CommandList& a_list) {
		auto& markers = a_list.dev->crashMarkers;
		if (a_list.crashMarkerSlot == UINT32_MAX)
			return;
		auto& own = markers.slots[a_list.crashMarkerSlot];
		if (own.live) {
			own.live = false;
			markers.freeSlots.push_back(a_list.crashMarkerSlot);
		}
		a_list.crashMarkerSlot = UINT32_MAX;
	}

	/** @brief Gives the list's recording a slot of its own (caller holds the mutex): the oldest free slot, its pair zeroed. */
	static void Dx12TakeCrashMarkerSlot(Dx12CommandList& a_list) {
		auto& markers = a_list.dev->crashMarkers;
		Dx12FreeCrashMarkerSlot(a_list);
		uint32_t slot = 0;
		if (!markers.freeSlots.empty()) {
			slot = markers.freeSlots.front();
			markers.freeSlots.pop_front();
		} else {
			slot = static_cast<uint32_t>(markers.recordings % Dx12CrashMarkers::kSlots);
			++markers.forcedReuse;
		}
		++markers.recordings;
		auto& own = markers.slots[slot];
		own.name = nullptr;
		own.markers.clear();
		own.endId = 0;
		own.submitSeq = 0;
		own.submits = own.call = own.place = own.lastCall = own.lastPlace = 0;
		own.queueKind = -1;
		own.queue = nullptr;
		own.live = true;
		own.recorded = std::chrono::steady_clock::now();
		own.type = a_list.type;
		markers.mapped[slot * 2] = 0;
		markers.mapped[slot * 2 + 1] = 0;
		a_list.crashMarkerSlot = slot;
	}

	/** @brief Writes a marker into the list: its recording's slot pair gets the begun (top of pipe) and finished (bottom of pipe) id. */
	static void Dx12WriteCrashMarker(Dx12CommandList& a_list, std::string_view a_name, bool a_end = false) noexcept {
		if (!a_list.dev || !a_list.dev->crashMarkers.enabled || !a_list.cl || a_list.bundle || !a_list.dev->pNativeDevice)
			return;
		auto& markers = a_list.dev->crashMarkers;
		if (!Dx12EnsureCrashMarkers(*a_list.dev))
			return;
		try {
			uint32_t id = 0;
			{
				const std::lock_guard lock(markers.mutex);
				if (a_list.crashMarkerSlot == UINT32_MAX)
					Dx12TakeCrashMarkerSlot(a_list);
				id = markers.nextId++;
				if (id == 0) id = markers.nextId++;
				const char* stored = markers.names.emplace(a_name.empty() ? std::string_view("(unnamed)") : a_name).first->c_str();
				auto& own = markers.slots[a_list.crashMarkerSlot];
				if (own.markers.size() < Dx12CrashMarkers::kSlotMarkers) own.markers.emplace_back(id, stored);
				if (a_end) {
					own.endId = id;
					own.name = markers.names.emplace(a_list.debugName).first->c_str();
				}
			}
			const D3D12_GPU_VIRTUAL_ADDRESS pair = markers.gpu + uint64_t(a_list.crashMarkerSlot) * 2 * sizeof(uint32_t);
			const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER params[2] = { { pair, id }, { pair + sizeof(uint32_t), id } };
			const D3D12_WRITEBUFFERIMMEDIATE_MODE modes[2] = { D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_IN, D3D12_WRITEBUFFERIMMEDIATE_MODE_MARKER_OUT };
			a_list.cl->WriteBufferImmediate(2, params, modes);
		} catch (...) {
		}
	}

	/** @brief A list begins a recording: it takes a new slot, so a submission of its last recording that still runs keeps its own. */
	static void Dx12BeginCrashMarkerRecording(Dx12CommandList& a_list) noexcept {
		if (!a_list.dev || !a_list.dev->crashMarkers.enabled || !a_list.dev->crashMarkers.mapped || a_list.bundle)
			return;
		try {
			const std::lock_guard lock(a_list.dev->crashMarkers.mutex);
			Dx12TakeCrashMarkerSlot(a_list);
		} catch (...) {
		}
	}

	/** @brief A list is destroyed: its recording's slot is free again. */
	static void Dx12ReleaseCrashMarkerSlot(Dx12CommandList& a_list) noexcept {
		if (!a_list.dev || !a_list.dev->crashMarkers.enabled || !a_list.dev->crashMarkers.mapped)
			return;
		try {
			const std::lock_guard lock(a_list.dev->crashMarkers.mutex);
			Dx12FreeCrashMarkerSlot(a_list);
		} catch (...) {
		}
	}

	/**
	 * @brief A submission to a queue of the given kind carries these recordings: their slots get its sequence number and their place.
	 * a_callStarts: the lists that begin an ExecuteCommandLists call, without the submission's first list.
	 */
	static void Dx12StampCrashMarkerSubmit(Dx12Device& a_impl, Span<CommandList> a_lists, const std::vector<uint32_t>& a_callStarts, int a_queueKind,
		ID3D12CommandQueue* a_queue) noexcept {
		auto& markers = a_impl.crashMarkers;
		if (!markers.enabled || !markers.mapped)
			return;
		try {
			const std::lock_guard lock(markers.mutex);
			const uint64_t seq = markers.nextSubmit++;
			uint32_t call = 0;
			uint32_t callStart = 0;
			for (uint32_t i = 0; i < a_lists.size; ++i) {
				if (call < a_callStarts.size() && a_callStarts[call] == i) {
					callStart = i;
					++call;
				}
				auto* state = dx12_detail::CL(&a_lists.data[i]);
				if (!state || state->crashMarkerSlot == UINT32_MAX)
					continue;
				auto& own = markers.slots[state->crashMarkerSlot];
				// A recording submitted again: its last execution is done (a list is never pending twice), so its pair starts over.
				if (own.submitSeq != 0) {
					markers.mapped[state->crashMarkerSlot * 2] = 0;
					markers.mapped[state->crashMarkerSlot * 2 + 1] = 0;
				}
				own.submitSeq = seq;
				++own.submits;
				own.lastCall = std::exchange(own.call, call);
				own.lastPlace = std::exchange(own.place, i - callStart);
				own.submitted = std::chrono::steady_clock::now();
				own.queueKind = a_queueKind;
				own.queue = a_queue;
			}
		} catch (...) {
		}
	}

	// Guards Dx12Timeline::queueRefs: queues submit on their own threads.
	static std::mutex g_dx12TimelineRefMutex;

#include "rhi_dx12_memory_tap.inl"
#include "rhi_dx12_pass_capture.inl"

	/** @brief A queue's debug name, for the report. */
	static std::string Dx12QueueName(ID3D12CommandQueue* a_queue) {
		if (!a_queue) return "(none)";
		wchar_t wide[128]{};
		UINT bytes = sizeof(wide) - sizeof(wchar_t);
		if (FAILED(a_queue->GetPrivateData(WKPDID_D3DDebugObjectNameW, &bytes, wide)))
			return std::format("queue {}", static_cast<void*>(a_queue));
		std::string name;
		for (const wchar_t* c = wide; *c; ++c) name += static_cast<char>(*c < 128 ? *c : '?');
		return name;
	}

	/**
	 * @brief At a removal: per queue, the newest submission whose recording finished and the submitted recordings that did not, in
	 * submission order, with their markers. A value in a slot older than its recording's first marker was written by another
	 * recording that once held the slot (counted, not printed).
	 */
	static void Dx12DumpCrashMarkers(Dx12Device& a_impl, Dx12TapStuckLists& a_stuck) noexcept {
		auto& markers = a_impl.crashMarkers;
		if (!markers.mapped)
			return;
		try {
			const std::lock_guard lock(markers.mutex);
			struct Entry {
				uint32_t slot;
				uint32_t begun;
				uint32_t finished;
			};
			struct QueueState {
				uint64_t lastDone = 0;
				std::chrono::steady_clock::time_point lastDoneAt{};
				std::vector<Entry> unfinished;
			};
			std::map<ID3D12CommandQueue*, QueueState> queues;
			const auto now = std::chrono::steady_clock::now();
			uint32_t done = 0, foreign = 0;
			for (uint32_t slot = 0; slot < Dx12CrashMarkers::kSlots; ++slot) {
				const auto& own = markers.slots[slot];
				if (own.submitSeq == 0 || own.markers.empty())
					continue;
				const uint32_t begun = markers.mapped[slot * 2];
				const uint32_t finished = markers.mapped[slot * 2 + 1];
				auto& queue = queues[own.queue];
				if (own.endId != 0 && finished == own.endId) {
					++done;
					if (own.submitSeq > queue.lastDone) {
						queue.lastDone = own.submitSeq;
						queue.lastDoneAt = own.submitted;
					}
					continue;
				}
				const uint32_t first = own.markers.front().first;
				if ((begun != 0 && begun < first) || (finished != 0 && finished < first)) {
					++foreign;
					continue;
				}
				queue.unfinished.push_back({ slot, begun, finished });
			}
			spdlog::error("D3D12 crash markers: {} recordings made ({} took a live slot), {} submitted ones in the slots finished, {} slots hold another "
						  "recording's marker",
				markers.recordings, markers.forcedReuse, done, foreign);
			const auto nameOf = [&](const Dx12CrashMarkers::Slot& a_own, uint32_t a_id) -> const char* {
				if (a_id == 0) return "(none)";
				const auto found = std::lower_bound(a_own.markers.begin(), a_own.markers.end(), a_id, [](const auto& a, uint32_t b) { return a.first < b; });
				return found != a_own.markers.end() && found->first == a_id ? found->second : "(not this recording's)";
			};
			for (auto& [queuePtr, queue] : queues) {
				std::sort(queue.unfinished.begin(), queue.unfinished.end(),
					[&](const Entry& a, const Entry& b) {
						const auto& x = markers.slots[a.slot];
						const auto& y = markers.slots[b.slot];
						return std::tie(x.submitSeq, x.call, x.place) < std::tie(y.submitSeq, y.call, y.place);
					});
				spdlog::error("D3D12 crash markers: queue '{}': newest finished submission #{} (submitted {:.1f} ms before this report), {} submitted "
							  "recordings unfinished",
					Dx12QueueName(queuePtr), queue.lastDone, std::chrono::duration<double, std::milli>(now - queue.lastDoneAt).count(), queue.unfinished.size());
				uint32_t unstarted = 0;
				for (const auto& entry : queue.unfinished) {
					const auto& own = markers.slots[entry.slot];
					const bool started = entry.begun != 0 || entry.finished != 0;
					a_stuck.Add(own, nameOf(own, entry.begun), nameOf(own, entry.finished), started);
					if (started)
						g_stoppedPasses.insert(g_stoppedPasses.end(), { nameOf(own, entry.begun), nameOf(own, entry.finished) });
					if (!started && unstarted++ >= 6)
						continue;
					const auto ago = [&](std::chrono::steady_clock::time_point a_at) { return std::chrono::duration<double, std::milli>(now - a_at).count(); };
					spdlog::error("D3D12 crash markers:  submission #{} list '{}': {}; began #{} '{}', finished #{} '{}' ({} markers; submitted {:.1f} ms "
								  "and recorded {:.1f} ms before this report; submission {} of the recording, call {} place {}, the time before call {} place {})",
						own.submitSeq, own.name ? own.name : "", started ? "STARTED, NOT FINISHED" : "not started", entry.begun, nameOf(own, entry.begun),
						entry.finished, nameOf(own, entry.finished), own.markers.size(), ago(own.submitted), ago(own.recorded),
						own.submits, own.call, own.place, own.lastCall, own.lastPlace);
					const auto at = [&](uint32_t id) {
						return static_cast<size_t>(std::lower_bound(own.markers.begin(), own.markers.end(), id, [](const auto& a, uint32_t b) { return a.first < b; }) - own.markers.begin());
					};
					// A started recording: the markers around where it stopped. An unstarted one: its first markers.
					const size_t from = started ? at((std::min)(entry.begun, entry.finished)) : 0;
					const size_t to = started ? (std::min)(own.markers.size(), at((std::max)(entry.begun, entry.finished)) + 6) : (std::min)(own.markers.size(), size_t(8));
					for (size_t i = from >= 6 ? from - 6 : 0; i < to && i < from + 96; ++i)
						spdlog::error("D3D12 crash markers:    #{} '{}'{}", own.markers[i].first, own.markers[i].second ? own.markers[i].second : "",
							own.markers[i].first == entry.begun && own.markers[i].first == entry.finished ? " <- began, finished" :
							own.markers[i].first == entry.begun                                         ? " <- began" :
							own.markers[i].first == entry.finished                                      ? " <- finished" :
																										  "");
				}
			}
		} catch (...) {
		}
	}

	static const char* BreadcrumbOpToString(D3D12_AUTO_BREADCRUMB_OP op) noexcept {
		switch (op) {
		case D3D12_AUTO_BREADCRUMB_OP_SETMARKER:                                      return "SetMarker";
		case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT:                                     return "BeginEvent";
		case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT:                                       return "EndEvent";
		case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED:                                  return "DrawInstanced";
		case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED:                           return "DrawIndexedInstanced";
		case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT:                                return "ExecuteIndirect";
		case D3D12_AUTO_BREADCRUMB_OP_DISPATCH:                                       return "Dispatch";
		case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION:                               return "CopyBufferRegion";
		case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION:                              return "CopyTextureRegion";
		case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE:                                   return "CopyResource";
		case D3D12_AUTO_BREADCRUMB_OP_COPYTILES:                                      return "CopyTiles";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE:                             return "ResolveSubresource";
		case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW:                          return "ClearRenderTargetView";
		case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW:                       return "ClearUnorderedAccessView";
		case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW:                          return "ClearDepthStencilView";
		case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER:                                return "ResourceBarrier";
		case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE:                                  return "ExecuteBundle";
		case D3D12_AUTO_BREADCRUMB_OP_PRESENT:                                        return "Present";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA:                               return "ResolveQueryData";
		case D3D12_AUTO_BREADCRUMB_OP_BEGINSUBMISSION:                                return "BeginSubmission";
		case D3D12_AUTO_BREADCRUMB_OP_ENDSUBMISSION:                                  return "EndSubmission";
		case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME:                                    return "DecodeFrame";
		case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES:                                  return "ProcessFrames";
		case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT:                           return "AtomicCopyBufferUINT";
		case D3D12_AUTO_BREADCRUMB_OP_ATOMICCOPYBUFFERUINT64:                         return "AtomicCopyBufferUINT64";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCEREGION:                       return "ResolveSubresourceRegion";
		case D3D12_AUTO_BREADCRUMB_OP_WRITEBUFFERIMMEDIATE:                           return "WriteBufferImmediate";
		case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME1:                                   return "DecodeFrame1";
		case D3D12_AUTO_BREADCRUMB_OP_SETPROTECTEDRESOURCESESSION:                    return "SetProtectedResourceSession";
		case D3D12_AUTO_BREADCRUMB_OP_DECODEFRAME2:                                   return "DecodeFrame2";
		case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES1:                                 return "ProcessFrames1";
		case D3D12_AUTO_BREADCRUMB_OP_BUILDRAYTRACINGACCELERATIONSTRUCTURE:            return "BuildRaytracingAccelerationStructure";
		case D3D12_AUTO_BREADCRUMB_OP_EMITRAYTRACINGACCELERATIONSTRUCTUREPOSTBUILDINFO:return "EmitRaytracingAccelerationStructurePostbuildInfo";
		case D3D12_AUTO_BREADCRUMB_OP_COPYRAYTRACINGACCELERATIONSTRUCTURE:             return "CopyRaytracingAccelerationStructure";
		case D3D12_AUTO_BREADCRUMB_OP_DISPATCHRAYS:                                   return "DispatchRays";
		case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEMETACOMMAND:                          return "InitializeMetaCommand";
		case D3D12_AUTO_BREADCRUMB_OP_EXECUTEMETACOMMAND:                             return "ExecuteMetaCommand";
		case D3D12_AUTO_BREADCRUMB_OP_ESTIMATEMOTION:                                 return "EstimateMotion";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVEMOTIONVECTORHEAP:                        return "ResolveMotionVectorHeap";
		case D3D12_AUTO_BREADCRUMB_OP_SETPIPELINESTATE1:                              return "SetPipelineState1";
		case D3D12_AUTO_BREADCRUMB_OP_INITIALIZEEXTENSIONCOMMAND:                     return "Initializeextensioncommand";
		case D3D12_AUTO_BREADCRUMB_OP_EXECUTEEXTENSIONCOMMAND:                        return "Executeextensioncommand";
		case D3D12_AUTO_BREADCRUMB_OP_DISPATCHMESH:                                   return "Dispatchmesh";
		case D3D12_AUTO_BREADCRUMB_OP_ENCODEFRAME:                                    return "Encodeframe";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVEENCODEROUTPUTMETADATA:                   return "Resolveencoderoutputmetadata";
		case D3D12_AUTO_BREADCRUMB_OP_BARRIER:                                        return "Barrier";
		case D3D12_AUTO_BREADCRUMB_OP_BEGIN_COMMAND_LIST:                             return "BeginCommandList";
		case D3D12_AUTO_BREADCRUMB_OP_DISPATCHGRAPH:                                  return "Dispatchgraph";
		case D3D12_AUTO_BREADCRUMB_OP_SETPROGRAM:                                     return "Setprogram";
		case D3D12_AUTO_BREADCRUMB_OP_ENCODEFRAME1:                                   return "Encodeframe1";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVEENCODEROUTPUTMETADATA1:                  return "Resolveencoderoutputmetadata1";
		case D3D12_AUTO_BREADCRUMB_OP_RESOLVEINPUTPARAMLAYOUT:                        return "Resolveinputparamlayout";
		case D3D12_AUTO_BREADCRUMB_OP_PROCESSFRAMES2:                                 return "Processframes2";
		case D3D12_AUTO_BREADCRUMB_OP_SET_WORK_GRAPH_MAXIMUM_GPU_INPUT_RECORDS:       return "SetWorkGraphMaximumGpuInputRecords";
		case D3D12_AUTO_BREADCRUMB_OP_WAITBARRIER:                                    return "Waitbarrier";
		case D3D12_AUTO_BREADCRUMB_OP_SIGNALBARRIER:                                  return "Signalbarrier";
		case D3D12_AUTO_BREADCRUMB_OP_CONVERT_LINEAR_ALGEBRA_MATRIX:                  return "ConvertLinearAlgebraMatrix";
		case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGIONS:                              return "Copybufferregions";
		case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGIONS:                             return "Copytextureregions";
		case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCES:                                  return "Copyresources";
		case D3D12_AUTO_BREADCRUMB_OP_ASYNCCOPYTILES:                                 return "Asynccopytiles";
		case D3D12_AUTO_BREADCRUMB_OP_ASYNCRESOLVESUBRESOURCEREGION:                  return "Asyncresolvesubresourceregion";
		case D3D12_AUTO_BREADCRUMB_OP_ASYNCRESOLVEQUERYDATA:                          return "Asyncresolvequerydata";
		case D3D12_AUTO_BREADCRUMB_OP_CLEARBOUNDDEPTHSTENCILVIEW:                     return "Clearbounddepthstencilview";
		case D3D12_AUTO_BREADCRUMB_OP_CLEARBOUNDRENDERTARGETVIEWS:                    return "Clearboundrendertargetviews";
		case D3D12_AUTO_BREADCRUMB_OP_CLEARTEXTURESUBRESOURCES:                       return "Cleartexturesubresources";
		case D3D12_AUTO_BREADCRUMB_OP_FILLBUFFERS:                                    return "Fillbuffers";
		default:                                                                      return "Unknown";
		}
	}

	static const char* DredAllocationTypeToString(D3D12_DRED_ALLOCATION_TYPE type) noexcept {
		switch (type) {
		case D3D12_DRED_ALLOCATION_TYPE_COMMAND_QUEUE:       return "CommandQueue";
		case D3D12_DRED_ALLOCATION_TYPE_COMMAND_ALLOCATOR:   return "CommandAllocator";
		case D3D12_DRED_ALLOCATION_TYPE_PIPELINE_STATE:      return "PipelineState";
		case D3D12_DRED_ALLOCATION_TYPE_COMMAND_LIST:        return "CommandList";
		case D3D12_DRED_ALLOCATION_TYPE_FENCE:               return "Fence";
		case D3D12_DRED_ALLOCATION_TYPE_DESCRIPTOR_HEAP:     return "DescriptorHeap";
		case D3D12_DRED_ALLOCATION_TYPE_HEAP:                return "Heap";
		case D3D12_DRED_ALLOCATION_TYPE_QUERY_HEAP:          return "QueryHeap";
		case D3D12_DRED_ALLOCATION_TYPE_COMMAND_SIGNATURE:   return "CommandSignature";
		case D3D12_DRED_ALLOCATION_TYPE_PIPELINE_LIBRARY:    return "PipelineLibrary";
		case D3D12_DRED_ALLOCATION_TYPE_VIDEO_DECODER:       return "VideoDecoder";
		case D3D12_DRED_ALLOCATION_TYPE_VIDEO_PROCESSOR:     return "VideoProcessor";
		case D3D12_DRED_ALLOCATION_TYPE_RESOURCE:            return "Resource";
		case D3D12_DRED_ALLOCATION_TYPE_PASS:                return "Pass";
		case D3D12_DRED_ALLOCATION_TYPE_CRYPTOSESSION:       return "CryptoSession";
		case D3D12_DRED_ALLOCATION_TYPE_CRYPTOSESSIONPOLICY: return "CryptoSessionPolicy";
		case D3D12_DRED_ALLOCATION_TYPE_PROTECTEDRESOURCESESSION: return "ProtectedResourceSession";
		case D3D12_DRED_ALLOCATION_TYPE_VIDEO_DECODER_HEAP:  return "VideoDecoderHeap";
		case D3D12_DRED_ALLOCATION_TYPE_COMMAND_POOL:        return "CommandPool";
		case D3D12_DRED_ALLOCATION_TYPE_COMMAND_RECORDER:    return "CommandRecorder";
		case D3D12_DRED_ALLOCATION_TYPE_STATE_OBJECT:        return "StateObject";
		case D3D12_DRED_ALLOCATION_TYPE_METACOMMAND:         return "MetaCommand";
		default:                                             return "Unknown";
		}
	}

	static void Dx12LogInfoQueueMessagesSince(ID3D12Device* device, UINT64 startIndex, UINT64 maxMessages = 16) noexcept
	{
		if (!device) return;

		ComPtr<ID3D12InfoQueue> iq;
		if (FAILED(device->QueryInterface(IID_PPV_ARGS(&iq))) || !iq) {
			return;
		}

		const UINT64 endIndex = iq->GetNumStoredMessagesAllowedByRetrievalFilter();
		if (endIndex <= startIndex) {
			return;
		}

		UINT64 firstIndex = startIndex;
		if (endIndex - firstIndex > maxMessages) {
			firstIndex = endIndex - maxMessages;
		}

		for (UINT64 index = firstIndex; index < endIndex; ++index) {
			SIZE_T messageBytes = 0;
			if (FAILED(iq->GetMessage(index, nullptr, &messageBytes)) || messageBytes == 0) {
				continue;
			}

			std::vector<char> storage(messageBytes);
			auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
			if (FAILED(iq->GetMessage(index, message, &messageBytes))) {
				continue;
			}

			spdlog::error(
				"D3D12 InfoQueue[{}]: severity={} category={} id={} {}",
				index,
				static_cast<uint32_t>(message->Severity),
				static_cast<uint32_t>(message->Category),
				static_cast<uint32_t>(message->ID),
				message->pDescription ? message->pDescription : "<no description>");
		}
	}

	static void CALLBACK Dx12DebugMessageCallback(
		D3D12_MESSAGE_CATEGORY category,
		D3D12_MESSAGE_SEVERITY severity,
		D3D12_MESSAGE_ID id,
		LPCSTR description,
		void*) noexcept
	{
		spdlog::error("D3D12 validation: severity={} category={} id={} {}",
			static_cast<uint32_t>(severity), static_cast<uint32_t>(category),
			static_cast<uint32_t>(id), description ? description : "<no description>");
	}

	static std::string Dx12WideToUtf8(const wchar_t* text) {
		if (!text) {
			return {};
		}
		const int required = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
		if (required <= 0) {
			return {};
		}
		std::string result(static_cast<size_t>(required - 1), '\0');
		WideCharToMultiByte(CP_UTF8, 0, text, -1, result.data(), required, nullptr, nullptr);
		return result;
	}

	// A hardware adapter with a feature level 12_0 device. With a_enhancedBarriers, also enhanced barriers: this backend records
	// ID3D12GraphicsCommandList7::Barrier only, with no ResourceBarrier path, so an adapter without them is no candidate when
	// BasicRHI picks one. The adapter a host names is taken without that check, and MissingRequiredFeatures names what it lacks.
	static bool Dx12IsUsableHardwareAdapter(IDXGIAdapter1* adapter, bool a_enhancedBarriers = true) noexcept {
		if (!adapter) {
			return false;
		}

		DXGI_ADAPTER_DESC1 desc{};
		if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) {
			return false;
		}

		ComPtr<ID3D12Device> device;
		if (FAILED(D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) {
			return false;
		}
		if (!a_enhancedBarriers) {
			return true;
		}

		D3D12_FEATURE_DATA_D3D12_OPTIONS12 options12{};
		return SUCCEEDED(device->CheckFeatureSupport(
			D3D12_FEATURE_D3D12_OPTIONS12,
			&options12,
			sizeof(options12)))
			&& options12.EnhancedBarriersSupported != FALSE;
	}

	static std::string Dx12AdapterName(IDXGIAdapter1* adapter) {
		if (!adapter) {
			return {};
		}

		DXGI_ADAPTER_DESC1 desc{};
		if (FAILED(adapter->GetDesc1(&desc))) {
			return {};
		}

		return Dx12WideToUtf8(desc.Description);
	}

	// a_enhancedBarriers asks the process's runtime for enhanced barriers. A host's Agility SDK factory brings its own runtime,
	// which has them where the process's (Windows 10's) does not, so the device creation checks them there instead.
	static ComPtr<IDXGIAdapter1> Dx12ChooseAdapter(IDXGIFactory7* factory, bool a_enhancedBarriers) noexcept {
		ComPtr<IDXGIAdapter1> selected;
		if (!factory) {
			return selected;
		}

		ComPtr<IDXGIFactory6> factory6;
		if (SUCCEEDED(factory->QueryInterface(IID_PPV_ARGS(&factory6))) && factory6) {
			for (UINT index = 0;; ++index) {
				ComPtr<IDXGIAdapter1> candidate;
				if (factory6->EnumAdapterByGpuPreference(
					index,
					DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
					IID_PPV_ARGS(&candidate)) == DXGI_ERROR_NOT_FOUND) {
					break;
				}

				if (Dx12IsUsableHardwareAdapter(candidate.Get(), a_enhancedBarriers)) {
					selected = candidate;
					return selected;
				}
			}
		}

		for (UINT index = 0;; ++index) {
			ComPtr<IDXGIAdapter1> candidate;
			if (factory->EnumAdapters1(index, &candidate) == DXGI_ERROR_NOT_FOUND) {
				break;
			}

			if (Dx12IsUsableHardwareAdapter(candidate.Get(), a_enhancedBarriers)) {
				selected = candidate;
				return selected;
			}
		}

		return selected;
	}

	static ComPtr<IDXGIAdapter1> Dx12FindAdapterByLuid(IDXGIFactory7* factory, uint64_t encodedLuid) noexcept {
		ComPtr<IDXGIAdapter1> selected;
		if (!factory) return selected;
		LUID luid{};
		luid.LowPart = static_cast<DWORD>(encodedLuid & 0xffffffffull);
		luid.HighPart = static_cast<LONG>((encodedLuid >> 32u) & 0xffffffffull);
		ComPtr<IDXGIAdapter4> adapter4;
		if (SUCCEEDED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter4))) && adapter4 &&
			Dx12IsUsableHardwareAdapter(adapter4.Get(), false)) {
			adapter4.As(&selected);
		}
		return selected;
	}

	// Private data on each native command list: its Dx12CommandList, so a device-removal report can name the open debug labels.
	static constexpr GUID kDx12ListOwnerGuid = { 0x6b1f3c2a, 0x52d4, 0x4c7e, { 0x9a, 0x11, 0x3e, 0x7d, 0x20, 0x45, 0x8c, 0x61 } };

	/** @brief The debug labels open at breadcrumb a_op of a DRED node, outermost first, from the list's recorded labels. */
	static std::string Dx12DredOpenLabels(const D3D12_AUTO_BREADCRUMB_NODE1& a_node, UINT32 a_op) noexcept {
		if (!a_node.pCommandList || !a_node.pCommandHistory) return {};
		Dx12CommandList* owner = nullptr;
		UINT size = sizeof(owner);
		if (FAILED(a_node.pCommandList->GetPrivateData(kDx12ListOwnerGuid, &size, &owner)) || !owner || size != sizeof(owner))
			return {};
		try {
			std::vector<uint32_t> open;
			uint32_t begun = 0;
			const UINT32 end = (std::min)(a_op + 1, a_node.BreadcrumbCount);
			for (UINT32 i = 0; i < end; ++i) {
				if (a_node.pCommandHistory[i] == D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT)
					open.push_back(begun++);
				else if (a_node.pCommandHistory[i] == D3D12_AUTO_BREADCRUMB_OP_ENDEVENT && !open.empty())
					open.pop_back();
			}
			std::string text;
			for (const uint32_t index : open) {
				if (!text.empty()) text += " > ";
				text += index < owner->labels.size() ? owner->labels[index] : std::string("?");
			}
			if (!owner->instrumentationPassName.empty()) text += " (pass " + owner->instrumentationPassName + ")";
			return text;
		} catch (...) {
			return {};
		}
	}

	static void LogDredData() noexcept {
		if (!g_dredDevice) return;

		HRESULT reason = g_dredDevice->GetDeviceRemovedReason();
		if (reason == S_OK) return; // device is fine

		// Before the state check, so a host waiting for loss reports sees the first one running.
		const DeviceLossReportScope reporting;
		uint32_t expectedState = 0;
		if (!g_dredReportState.compare_exchange_strong(
				expectedState,
				1,
				std::memory_order_acq_rel,
				std::memory_order_acquire)) {
			return;
		}

		spdlog::error("======== DEVICE REMOVED (reason 0x{:08X}) – DRED Report ========", static_cast<unsigned>(reason));
		{
			Dx12TapStuckLists stuck;
			if (g_dredImpl) Dx12DumpCrashMarkers(*g_dredImpl, stuck);
			Dx12TapReport(nullptr, "device lost", true, stuck);
		}
		// The host's loss callback once the report is logged, however it ends.
		struct NotifyOnExit {
			HRESULT reason;
			uint64_t faultAddress = 0;
			~NotifyOnExit() {
				char where[64]{};
				std::snprintf(where, sizeof(where), "D3D12 device removed (reason 0x%08X)", static_cast<unsigned>(reason));
				DeviceLossInfo info;
				info.backend = "d3d12";
				info.where = where;
				info.faultAddress = faultAddress;
				info.faultKind = faultAddress ? "page fault" : "";
				NotifyDeviceLoss(info);
			}
		} notify{ reason };

		ComPtr<ID3D12DeviceRemovedExtendedData1> pDred;
		if (FAILED(g_dredDevice->QueryInterface(IID_PPV_ARGS(&pDred)))) {
			spdlog::error("  Could not query ID3D12DeviceRemovedExtendedData1.");
			Dx12LogInfoQueueMessagesSince(g_dredDevice, 0, 256);
			g_dredReportState.store(2, std::memory_order_release);
			return;
		}

		// The page fault goes first and is flushed, because the process often dies before a long breadcrumb list is written.
		D3D12_DRED_PAGE_FAULT_OUTPUT1 pageFaultOutput{};
		if (SUCCEEDED(pDred->GetPageFaultAllocationOutput1(&pageFaultOutput))) {
			if (pageFaultOutput.PageFaultVA != 0) {
				notify.faultAddress = pageFaultOutput.PageFaultVA;
				spdlog::error("  GPU Page Fault VA: 0x{:016X}", pageFaultOutput.PageFaultVA);

				auto logAllocList = [](const char* label, const D3D12_DRED_ALLOCATION_NODE1* node) {
					if (!node) { spdlog::error("    {}: (none)", label); return; }
					spdlog::error("    {}:", label);
					while (node) {
						const char* name = node->ObjectNameA ? node->ObjectNameA : "<unnamed>";
						spdlog::error("      - '{}' ({})", name, DredAllocationTypeToString(node->AllocationType));
						node = node->pNext;
					}
				};

				logAllocList("Existing allocations matching fault VA", pageFaultOutput.pHeadExistingAllocationNode);
				logAllocList("Recently freed allocations matching fault VA", pageFaultOutput.pHeadRecentFreedAllocationNode);
			} else {
				spdlog::error("  No GPU page fault reported.");
			}
		} else {
			spdlog::error("  GetPageFaultAllocationOutput1 failed.");
		}
		spdlog::default_logger()->flush();

		// ---- Auto Breadcrumbs ----
		D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 breadcrumbsOutput{};
		if (SUCCEEDED(pDred->GetAutoBreadcrumbsOutput1(&breadcrumbsOutput))) {
			const D3D12_AUTO_BREADCRUMB_NODE1* node = breadcrumbsOutput.pHeadAutoBreadcrumbNode;
			int nodeIdx = 0;
			int finishedNodes = 0;
			while (node) {
				// A list whose last breadcrumb completed cannot hold the fault.
				if (node->pLastBreadcrumbValue && *node->pLastBreadcrumbValue >= node->BreadcrumbCount) {
					++finishedNodes;
					node = node->pNext;
					nodeIdx++;
					continue;
				}
				const std::string clName = node->pCommandListDebugNameA
					? node->pCommandListDebugNameA
					: (node->pCommandListDebugNameW
						? Dx12WideToUtf8(node->pCommandListDebugNameW)
						: "<unnamed>");
				const std::string cqName = node->pCommandQueueDebugNameA
					? node->pCommandQueueDebugNameA
					: (node->pCommandQueueDebugNameW
						? Dx12WideToUtf8(node->pCommandQueueDebugNameW)
						: "<unnamed>");
				const UINT32   count  = node->BreadcrumbCount;
				const UINT32   last   = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0;

				spdlog::error("  [Breadcrumb Node {}] CmdList='{}' Queue='{}' Ops={} Completed={}",
					nodeIdx, clName, cqName, count, last);

				// The breadcrumb value counts the completed ops, so op `last` is the first one the GPU did not finish.
				if (node->pCommandHistory && count > 0) {
					UINT32 start = (last >= 3) ? last - 3 : 0;
					UINT32 end   = (last + 4 < count) ? last + 4 : count;
					for (UINT32 i = start; i < end; ++i) {
						const char* marker = (i + 1 == last) ? " <<< LAST COMPLETED" : (i == last) ? " <<< NOT COMPLETED" : "";
						spdlog::error("    [{:5}] {} ({}){}", i, BreadcrumbOpToString(node->pCommandHistory[i]), static_cast<int>(node->pCommandHistory[i]), marker);
					}
					// The first unfinished op that does work (not a label's begin or end).
					UINT32 working = last < count ? last : count - 1;
					while (working + 1 < count && (node->pCommandHistory[working] == D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT ||
							node->pCommandHistory[working] == D3D12_AUTO_BREADCRUMB_OP_ENDEVENT || node->pCommandHistory[working] == D3D12_AUTO_BREADCRUMB_OP_SETMARKER))
						++working;
					const std::string labels = Dx12DredOpenLabels(*node, working);
					if (!labels.empty()) spdlog::error("      open labels at op {} ({}): {}", working, BreadcrumbOpToString(node->pCommandHistory[working]), labels);
				}
				if (node->pBreadcrumbContexts && node->BreadcrumbContextsCount > 0) {
					const UINT32 contextStart = last >= 4 ? last - 4 : 0;
					const UINT32 contextEnd = last + 5;
					// The pass enclosing the faulting op: the last context recorded at or before it, however far back.
					const D3D12_DRED_BREADCRUMB_CONTEXT* enclosing = nullptr;
					for (UINT32 contextIndex = 0; contextIndex < node->BreadcrumbContextsCount; ++contextIndex) {
						const auto& context = node->pBreadcrumbContexts[contextIndex];
						if (context.BreadcrumbIndex <= last && (!enclosing || context.BreadcrumbIndex >= enclosing->BreadcrumbIndex)) enclosing = &context;
					}
					if (enclosing && enclosing->BreadcrumbIndex < contextStart) {
						spdlog::error("      enclosing context breadcrumb={} '{}'", enclosing->BreadcrumbIndex,
							enclosing->pContextString ? Dx12WideToUtf8(enclosing->pContextString) : "<null>");
					}
					// A list the GPU was part-way through: every context, which names the passes it ran before the fault.
					const bool inProgress = last > 0 && last + 1 < count;
					for (UINT32 contextIndex = 0; contextIndex < node->BreadcrumbContextsCount; ++contextIndex) {
						const auto& context = node->pBreadcrumbContexts[contextIndex];
						if (!inProgress && (context.BreadcrumbIndex < contextStart || context.BreadcrumbIndex > contextEnd)) {
							continue;
						}
						spdlog::error(
							"      context[{}] breadcrumb={} '{}'",
							contextIndex,
							context.BreadcrumbIndex,
							context.pContextString ? Dx12WideToUtf8(context.pContextString) : "<null>");
					}
				}
				node = node->pNext;
				nodeIdx++;
			}
			if (nodeIdx == 0) spdlog::error("  No auto-breadcrumb nodes.");
			else spdlog::error("  {} of {} breadcrumb nodes had finished (not listed).", finishedNodes, nodeIdx);
		} else {
			spdlog::error("  GetAutoBreadcrumbsOutput1 failed.");
		}
		spdlog::default_logger()->flush();

		Dx12LogInfoQueueMessagesSince(g_dredDevice, 0, 256);
		if (g_logQueueIndirects) g_logQueueIndirects(g_dredImpl);

		spdlog::error("======== END DRED Report ========");
		g_dredReportState.store(2, std::memory_order_release);
	}

	namespace {
		static const char* Dx12CommandQueueTypeName(D3D12_COMMAND_LIST_TYPE type) noexcept
		{
			switch (type) {
			case D3D12_COMMAND_LIST_TYPE_DIRECT: return "direct";
			case D3D12_COMMAND_LIST_TYPE_BUNDLE: return "bundle";
			case D3D12_COMMAND_LIST_TYPE_COMPUTE: return "compute";
			case D3D12_COMMAND_LIST_TYPE_COPY: return "copy";
			case D3D12_COMMAND_LIST_TYPE_VIDEO_DECODE: return "video_decode";
			case D3D12_COMMAND_LIST_TYPE_VIDEO_PROCESS: return "video_process";
			case D3D12_COMMAND_LIST_TYPE_VIDEO_ENCODE: return "video_encode";
			default: return "unknown";
			}
		}

		static void Dx12WaitQueueIdle(Dx12QueueState& q) noexcept
		{
			if (!q.pNativeQueue || !q.fence) return;

			const D3D12_COMMAND_QUEUE_DESC queueDesc = q.pNativeQueue->GetDesc();
			const char* queueType = Dx12CommandQueueTypeName(queueDesc.Type);
			UINT64 v = 0;
			HRESULT signalHr = S_OK;
			{
				const std::lock_guard lock(*q.progressMutex);
				v = ++*q.value;
				signalHr = q.pNativeQueue->Signal(q.fence.Get(), v);
			}
			if (FAILED(signalHr)) {
				spdlog::warn(
					"DX12 WaitQueueIdle failed to signal queue type={} target={} hr=0x{:08X} completed={}",
					queueType,
					v,
					static_cast<unsigned>(signalHr),
					q.fence->GetCompletedValue());
				return;
			}

			if (q.fence->GetCompletedValue() < v) {
				const HANDLE e = CreateEvent(nullptr, FALSE, FALSE, nullptr);
				if (!e) return; // best-effort teardown
				(void)q.fence->SetEventOnCompletion(v, e);
				uint32_t waitTimeouts = 0u;
				for (;;) {
					const DWORD waitResult = WaitForSingleObject(e, 1000);
					if (waitResult == WAIT_OBJECT_0) {
						break;
					}
					if (waitResult != WAIT_TIMEOUT) {
						spdlog::warn(
							"DX12 WaitQueueIdle wait failed queue type={} target={} completed={} waitResult={}",
							queueType,
							v,
							q.fence->GetCompletedValue(),
							waitResult);
						break;
					}
					++waitTimeouts;
					if (waitTimeouts == 5u || waitTimeouts == 30u || (waitTimeouts % 60u) == 0u) {
						spdlog::warn(
							"DX12 WaitQueueIdle timed out: queue type={} target={} completed={} waitTimeouts={}",
							queueType,
							v,
							q.fence->GetCompletedValue(),
							waitTimeouts);
					}
				}
				CloseHandle(e);
			}
		}

		static void Dx12ReportLiveObjects(ID3D12Device* device, const char* phase) noexcept
		{
			if (!device) return;

			Microsoft::WRL::ComPtr<ID3D12DebugDevice> dbgDev;
			if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&dbgDev))))
			{
				if (phase)
				{
					OutputDebugStringA("\n====================================================\n");
					OutputDebugStringA(phase);
					OutputDebugStringA("\n====================================================\n");
				}

				// Disable break-on-severity
				ComPtr<ID3D12InfoQueue> iq; if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&iq)))) {
					D3D12_MESSAGE_ID blocked[] = {
						static_cast<D3D12_MESSAGE_ID>(1356),
						static_cast<D3D12_MESSAGE_ID>(1328),
						static_cast<D3D12_MESSAGE_ID>(1008)
					};
					D3D12_INFO_QUEUE_FILTER f{};
					f.DenyList.NumIDs = static_cast<UINT>(_countof(blocked));
					f.DenyList.pIDList = blocked;
					iq->AddStorageFilterEntries(&f);
					(void)iq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, false);
					(void)iq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, false);
				}

				// IGNORE_INTERNAL reduces noise from runtime-owned objects.
				(void)dbgDev->ReportLiveDeviceObjects(
					D3D12_RLDO_DETAIL | D3D12_RLDO_IGNORE_INTERNAL
				);
			}
		}

		static UINT64 Dx12GetInfoQueueMessageCount(ID3D12Device* device) noexcept
		{
			if (!device) return 0;

			ComPtr<ID3D12InfoQueue> iq;
			if (FAILED(device->QueryInterface(IID_PPV_ARGS(&iq))) || !iq) {
				return 0;
			}

			return iq->GetNumStoredMessagesAllowedByRetrievalFilter();
		}

		static void DxgiReportLiveObjects(const char* phase) noexcept
		{
			Microsoft::WRL::ComPtr<IDXGIDebug1> dxgiDebug;
			if (SUCCEEDED(DXGIGetDebugInterface1(0, IID_PPV_ARGS(&dxgiDebug))))
			{
				if (phase)
				{
					OutputDebugStringA("\n================ DXGI LIVE OBJECTS ================\n");
					OutputDebugStringA(phase);
					OutputDebugStringA("\n===================================================\n");
				}
				(void)dxgiDebug->ReportLiveObjects(DXGI_DEBUG_ALL, DXGI_DEBUG_RLO_DETAIL);
			}
		}

		static bool Dx12IsRayTracingShaderStage(ShaderStage stage) noexcept {
			switch (stage) {
			case ShaderStage::RayGen:
			case ShaderStage::Miss:
			case ShaderStage::ClosestHit:
			case ShaderStage::AnyHit:
			case ShaderStage::Intersection:
			case ShaderStage::Callable:
				return true;
			default:
				return false;
			}
		}

		static D3D12_HIT_GROUP_TYPE Dx12HitGroupType(RayTracingShaderGroupType type) noexcept {
			switch (type) {
			case RayTracingShaderGroupType::ProceduralHitGroup: return D3D12_HIT_GROUP_TYPE_PROCEDURAL_PRIMITIVE;
			case RayTracingShaderGroupType::TrianglesHitGroup:
			default: return D3D12_HIT_GROUP_TYPE_TRIANGLES;
			}
		}

		static bool Dx12EnablePreviewRayTracing() noexcept {
			const UUID features[] = { D3D12ExperimentalShaderModels, D3D12RaytracingPreview };
			const HRESULT hr = D3D12EnableExperimentalFeatures(static_cast<UINT>(std::size(features)), features, nullptr, nullptr);
			if (FAILED(hr)) {
				// E_NOINTERFACE: Windows Developer Mode is off, or the loaded runtime isn't the preview.
				spdlog::warn("DX12 preview raytracing unavailable: D3D12EnableExperimentalFeatures hr=0x{:08X}", static_cast<uint32_t>(hr));
				return false;
			}
			spdlog::info("DX12 preview raytracing enabled (experimental shader models, Raytracing2)");
			return true;
		}

		static D3D12_RAYTRACING_PIPELINE_FLAGS Dx12RtPipelineFlags(RayTracingPipelineFlags flags) noexcept {
			const uint32_t bits = static_cast<uint32_t>(flags);
			D3D12_RAYTRACING_PIPELINE_FLAGS out = D3D12_RAYTRACING_PIPELINE_FLAG_NONE;
			if ((bits & RTPipeline_SkipTriangles) != 0) out |= D3D12_RAYTRACING_PIPELINE_FLAG_SKIP_TRIANGLES;
			if ((bits & RTPipeline_SkipProceduralPrimitives) != 0) out |= D3D12_RAYTRACING_PIPELINE_FLAG_SKIP_PROCEDURAL_PRIMITIVES;
			if ((bits & RTPipeline_AllowClusteredGeometry) != 0) out |= D3D12_RAYTRACING_PIPELINE_FLAG_ALLOW_CLUSTERED_GEOMETRY;
			if ((bits & RTPipeline_AllowOpacityMicromaps) != 0) out |= D3D12_RAYTRACING_PIPELINE_FLAG_ALLOW_OPACITY_MICROMAPS;
			return out;
		}

		static Result Dx12CreateRayTracingPipeline(Device* d, const SubobjRayTracingPipeline& rt, PipelinePtr& out) noexcept {
			auto* dimpl = static_cast<Dx12Device*>(d ? d->impl : nullptr);
			if (!dimpl || !dimpl->pNativeDevice || rt.shaders.size == 0 || rt.shaderGroups.size == 0) {
				out.Reset();
				RHI_FAIL(Result::InvalidArgument);
			}

			D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
			const HRESULT featureHr = dimpl->pNativeDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5));
			if (FAILED(featureHr) || options5.RaytracingTier == D3D12_RAYTRACING_TIER_NOT_SUPPORTED) {
				out.Reset();
				RHI_FAIL(Result::Unsupported);
			}
			if ((static_cast<uint32_t>(rt.flags) & RTPipeline_AllowClusteredGeometry) != 0 && !dimpl->pNativeDeviceRaytracing2) {
				out.Reset();
				RHI_FAIL(Result::Unsupported);
			}
			if ((static_cast<uint32_t>(rt.flags) & RTPipeline_AllowOpacityMicromaps) != 0 && options5.RaytracingTier < D3D12_RAYTRACING_TIER_1_2) {
				out.Reset();
				RHI_FAIL(Result::Unsupported);
			}

			struct StringStore {
				std::deque<std::wstring> ws;
				LPCWSTR W(const char* s) {
					ws.emplace_back(s2ws(std::string(s ? s : "")));
					return ws.back().c_str();
				}
			};
			StringStore strings;

			CD3DX12_STATE_OBJECT_DESC soDesc(rt.library ? D3D12_STATE_OBJECT_TYPE_COLLECTION : D3D12_STATE_OBJECT_TYPE_RAYTRACING_PIPELINE);

			for (PipelineHandle libraryHandle : rt.libraries) {
				Dx12Pipeline* library = dimpl->pipelines.get(libraryHandle);
				if (!library || !library->isRayTracingLibrary || !library->stateObject) {
					out.Reset();
					RHI_FAIL(Result::InvalidArgument);
				}
				auto* existing = soDesc.CreateSubobject<CD3DX12_EXISTING_COLLECTION_SUBOBJECT>();
				existing->SetExistingCollection(library->stateObject.Get());
			}

			for (const SubobjShader& shader : rt.shaders) {
				if (!Dx12IsRayTracingShaderStage(shader.stage) || !shader.bytecode.data || shader.bytecode.size == 0 || shader.entryPoint.empty()) {
					out.Reset();
					RHI_FAIL(Result::InvalidArgument);
				}
				Dx12TrackLocalShaderEntryPoint(dimpl, shader);

				auto* lib = soDesc.CreateSubobject<CD3DX12_DXIL_LIBRARY_SUBOBJECT>();
				D3D12_SHADER_BYTECODE bytecode{ shader.bytecode.data, shader.bytecode.size };
				lib->SetDXILLibrary(&bytecode);
				lib->DefineExport(strings.W(shader.entryPoint.c_str()));
			}

			if (rt.globalLayout.valid()) {
				const auto* layout = dimpl->pipelineLayouts.get(rt.globalLayout);
				if (!layout || !layout->root) {
					out.Reset();
					RHI_FAIL(Result::InvalidArgument);
				}
				auto* grs = soDesc.CreateSubobject<CD3DX12_GLOBAL_ROOT_SIGNATURE_SUBOBJECT>();
				grs->SetRootSignature(layout->root.Get());
			}

			for (const LocalRootAssociation& assoc : rt.localRootAssociations) {
				const auto* layout = dimpl->pipelineLayouts.get(assoc.localRootSignature);
				if (!layout || !layout->root || assoc.exports.size == 0) {
					out.Reset();
					RHI_FAIL(Result::InvalidArgument);
				}
				auto* lrs = soDesc.CreateSubobject<CD3DX12_LOCAL_ROOT_SIGNATURE_SUBOBJECT>();
				lrs->SetRootSignature(layout->root.Get());

				auto* association = soDesc.CreateSubobject<CD3DX12_SUBOBJECT_TO_EXPORTS_ASSOCIATION_SUBOBJECT>();
				association->SetSubobjectToAssociate(*lrs);
				for (const char* exportName : assoc.exports) {
					if (exportName && exportName[0] != '\0') association->AddExport(strings.W(exportName));
				}
			}

			std::vector<std::wstring> groupExportNames;
			groupExportNames.reserve(rt.shaderGroups.size);
			for (const RayTracingShaderGroupDesc& group : rt.shaderGroups) {
				if (group.type == RayTracingShaderGroupType::General) {
					const char* shaderExport = group.generalShader ? group.generalShader : group.name;
					if (!shaderExport || shaderExport[0] == '\0') {
						out.Reset();
						RHI_FAIL(Result::InvalidArgument);
					}
					groupExportNames.emplace_back(s2ws(shaderExport));
					continue;
				}

				if (!group.name || group.name[0] == '\0') {
					out.Reset();
					RHI_FAIL(Result::InvalidArgument);
				}
				auto* hitGroup = soDesc.CreateSubobject<CD3DX12_HIT_GROUP_SUBOBJECT>();
				hitGroup->SetHitGroupExport(strings.W(group.name));
				hitGroup->SetHitGroupType(Dx12HitGroupType(group.type));
				if (group.closestHitShader && group.closestHitShader[0] != '\0') hitGroup->SetClosestHitShaderImport(strings.W(group.closestHitShader));
				if (group.anyHitShader && group.anyHitShader[0] != '\0') hitGroup->SetAnyHitShaderImport(strings.W(group.anyHitShader));
				if (group.intersectionShader && group.intersectionShader[0] != '\0') hitGroup->SetIntersectionShaderImport(strings.W(group.intersectionShader));
				groupExportNames.emplace_back(s2ws(group.name));
			}

			auto* shaderConfig = soDesc.CreateSubobject<CD3DX12_RAYTRACING_SHADER_CONFIG_SUBOBJECT>();
			shaderConfig->Config(rt.shaderConfig.maxPayloadSizeInBytes, rt.shaderConfig.maxAttributeSizeInBytes);
			if (!groupExportNames.empty()) {
				auto* association = soDesc.CreateSubobject<CD3DX12_SUBOBJECT_TO_EXPORTS_ASSOCIATION_SUBOBJECT>();
				association->SetSubobjectToAssociate(*shaderConfig);
				for (const std::wstring& exportName : groupExportNames) {
					association->AddExport(exportName.c_str());
				}
			}

			// A collection carries the pipeline configuration too: its shaders are compiled when it is created, and an
			// executable state object takes a collection only when their configurations match.
			{
				const D3D12_RAYTRACING_PIPELINE_FLAGS nativeFlags = Dx12RtPipelineFlags(rt.flags);
				if (nativeFlags != D3D12_RAYTRACING_PIPELINE_FLAG_NONE) {
					if (options5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1) {
						out.Reset();
						RHI_FAIL(Result::Unsupported);
					}
					auto* pipelineConfig = soDesc.CreateSubobject<CD3DX12_RAYTRACING_PIPELINE_CONFIG1_SUBOBJECT>();
					pipelineConfig->Config(rt.pipelineConfig.maxTraceRecursionDepth, nativeFlags);
				}
				else {
					auto* pipelineConfig = soDesc.CreateSubobject<CD3DX12_RAYTRACING_PIPELINE_CONFIG_SUBOBJECT>();
					pipelineConfig->Config(rt.pipelineConfig.maxTraceRecursionDepth);
				}
			}

			UINT64 infoQueueStart = 0;
			ComPtr<ID3D12InfoQueue> infoQueue;
			if (SUCCEEDED(dimpl->pNativeDevice->QueryInterface(IID_PPV_ARGS(&infoQueue))) && infoQueue) {
				infoQueueStart = infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
			}
			ComPtr<ID3D12StateObject> stateObject;
			if (const HRESULT hr = dimpl->pNativeDevice->CreateStateObject(soDesc, IID_PPV_ARGS(&stateObject)); FAILED(hr)) {
				Dx12LogInfoQueueMessagesSince(dimpl->pNativeDevice.Get(), infoQueueStart, 16);
				out.Reset();
				RHI_FAIL(ToRHI(hr));
			}

			ComPtr<ID3D12StateObjectProperties> properties;
			if (const HRESULT hr = stateObject.As(&properties); FAILED(hr) || !properties) {
				out.Reset();
				RHI_FAIL(Result::Failed);
			}

			// Group handles are read by index: this object's own groups, then each existing collection's, in order.
			for (PipelineHandle libraryHandle : rt.libraries) {
				if (Dx12Pipeline* library = dimpl->pipelines.get(libraryHandle)) {
					groupExportNames.insert(groupExportNames.end(), library->rayTracingGroupExportNames.begin(), library->rayTracingGroupExportNames.end());
				}
			}
			const auto handle = dimpl->pipelines.alloc(Dx12Pipeline(stateObject, properties, std::move(groupExportNames), dimpl, rt.library));
			Pipeline ret(handle);
			ret.vt = &g_psovt;
			ret.impl = dimpl;
			out = MakePipelinePtr(d, ret, dimpl->selfWeak.lock());
			return Result::Ok;
		}

		// A pipeline layout's root signature carries the hash of its serialized description, so a pipeline cache key can
		// name the root signature by content rather than by pointer.
		static constexpr GUID kDx12RootSignatureHashGuid = { 0x5b8d2c61, 0x93a4, 0x4f0e, { 0x8c, 0x27, 0x1d, 0x6e, 0x4a, 0x90, 0xb3, 0x52 } };

		// A subobject in a PSO stream is laid out as PsoStreamBuilder writes it: a PsoSubobject of its value type.
		template<class T>
		using Dx12StreamSlot = PsoSubobject<T, D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MAX_VALID>;

		template<class T>
		static const T& Dx12StreamValue(const uint8_t* subobject) noexcept {
			return *reinterpret_cast<const T*>(subobject + offsetof(Dx12StreamSlot<T>, Value));
		}

		template<class T>
		static constexpr size_t Dx12StreamSubobjectSize() noexcept {
			return sizeof(Dx12StreamSlot<T>);
		}

		static void Dx12HashStencilOp(detail::Fnv1a64& hash, const D3D12_DEPTH_STENCILOP_DESC& op) noexcept {
			hash.AddValue(op.StencilFailOp);
			hash.AddValue(op.StencilDepthFailOp);
			hash.AddValue(op.StencilPassOp);
			hash.AddValue(op.StencilFunc);
		}

		static void Dx12HashStencilOp1(detail::Fnv1a64& hash, const D3D12_DEPTH_STENCILOP_DESC1& op) noexcept {
			hash.AddValue(op.StencilFailOp);
			hash.AddValue(op.StencilDepthFailOp);
			hash.AddValue(op.StencilPassOp);
			hash.AddValue(op.StencilFunc);
			hash.AddValue(op.StencilReadMask);
			hash.AddValue(op.StencilWriteMask);
		}

		// The pipeline cache key of a PSO stream: every subobject by content, field by field where a struct has padding or
		// pointers. False for a subobject this does not know, which leaves that pipeline uncached.
		static bool Dx12PipelineStreamKey(const D3D12_PIPELINE_STATE_STREAM_DESC& stream, uint64_t& key) noexcept {
			constexpr uint32_t kKeyVersion = 1u;
			detail::Fnv1a64 hash;
			hash.AddValue(kKeyVersion);
			const auto* bytes = static_cast<const uint8_t*>(stream.pPipelineStateSubobjectStream);
			size_t offset = 0;
			while (offset < stream.SizeInBytes) {
				const uint8_t* subobject = bytes + offset;
				D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type{};
				std::memcpy(&type, subobject, sizeof(type));
				hash.AddValue(type);
				size_t size = 0;
				auto shader = [&]() {
					const auto& bytecode = Dx12StreamValue<D3D12_SHADER_BYTECODE>(subobject);
					hash.AddValue(static_cast<uint64_t>(bytecode.BytecodeLength));
					hash.Add(bytecode.pShaderBytecode, bytecode.BytecodeLength);
					size = Dx12StreamSubobjectSize<D3D12_SHADER_BYTECODE>();
				};
				auto plain = [&]<class T>(const T*) {
					hash.AddValue(Dx12StreamValue<T>(subobject));
					size = Dx12StreamSubobjectSize<T>();
				};
				switch (type) {
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE: {
					ID3D12RootSignature* root = Dx12StreamValue<ID3D12RootSignature*>(subobject);
					uint64_t rootHash = 0;
					UINT rootHashSize = sizeof(rootHash);
					if (!root || FAILED(root->GetPrivateData(kDx12RootSignatureHashGuid, &rootHashSize, &rootHash)) || rootHashSize != sizeof(rootHash)) {
						return false;
					}
					hash.AddValue(rootHash);
					size = Dx12StreamSubobjectSize<ID3D12RootSignature*>();
				} break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS:
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS:
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS:
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS:
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS:
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS:
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_AS:
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_MS:
					shader();
					break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND: {
					const auto& blend = Dx12StreamValue<D3D12_BLEND_DESC>(subobject);
					hash.AddValue(blend.AlphaToCoverageEnable);
					hash.AddValue(blend.IndependentBlendEnable);
					for (const D3D12_RENDER_TARGET_BLEND_DESC& target : blend.RenderTarget) {
						hash.AddValue(target.BlendEnable);
						hash.AddValue(target.LogicOpEnable);
						hash.AddValue(target.SrcBlend);
						hash.AddValue(target.DestBlend);
						hash.AddValue(target.BlendOp);
						hash.AddValue(target.SrcBlendAlpha);
						hash.AddValue(target.DestBlendAlpha);
						hash.AddValue(target.BlendOpAlpha);
						hash.AddValue(target.LogicOp);
						hash.AddValue(target.RenderTargetWriteMask);
					}
					size = Dx12StreamSubobjectSize<D3D12_BLEND_DESC>();
				} break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL: {
					const auto& depth = Dx12StreamValue<D3D12_DEPTH_STENCIL_DESC>(subobject);
					hash.AddValue(depth.DepthEnable);
					hash.AddValue(depth.DepthWriteMask);
					hash.AddValue(depth.DepthFunc);
					hash.AddValue(depth.StencilEnable);
					hash.AddValue(depth.StencilReadMask);
					hash.AddValue(depth.StencilWriteMask);
					Dx12HashStencilOp(hash, depth.FrontFace);
					Dx12HashStencilOp(hash, depth.BackFace);
					size = Dx12StreamSubobjectSize<D3D12_DEPTH_STENCIL_DESC>();
				} break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1: {
					const auto& depth = Dx12StreamValue<D3D12_DEPTH_STENCIL_DESC1>(subobject);
					hash.AddValue(depth.DepthEnable);
					hash.AddValue(depth.DepthWriteMask);
					hash.AddValue(depth.DepthFunc);
					hash.AddValue(depth.StencilEnable);
					hash.AddValue(depth.StencilReadMask);
					hash.AddValue(depth.StencilWriteMask);
					Dx12HashStencilOp(hash, depth.FrontFace);
					Dx12HashStencilOp(hash, depth.BackFace);
					hash.AddValue(depth.DepthBoundsTestEnable);
					size = Dx12StreamSubobjectSize<D3D12_DEPTH_STENCIL_DESC1>();
				} break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2: {
					const auto& depth = Dx12StreamValue<D3D12_DEPTH_STENCIL_DESC2>(subobject);
					hash.AddValue(depth.DepthEnable);
					hash.AddValue(depth.DepthWriteMask);
					hash.AddValue(depth.DepthFunc);
					hash.AddValue(depth.StencilEnable);
					Dx12HashStencilOp1(hash, depth.FrontFace);
					Dx12HashStencilOp1(hash, depth.BackFace);
					hash.AddValue(depth.DepthBoundsTestEnable);
					size = Dx12StreamSubobjectSize<D3D12_DEPTH_STENCIL_DESC2>();
				} break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT: {
					const auto& layout = Dx12StreamValue<D3D12_INPUT_LAYOUT_DESC>(subobject);
					hash.AddValue(layout.NumElements);
					for (UINT index = 0; index < layout.NumElements; ++index) {
						const D3D12_INPUT_ELEMENT_DESC& element = layout.pInputElementDescs[index];
						hash.AddString(element.SemanticName);
						hash.AddValue(element.SemanticIndex);
						hash.AddValue(element.Format);
						hash.AddValue(element.InputSlot);
						hash.AddValue(element.AlignedByteOffset);
						hash.AddValue(element.InputSlotClass);
						hash.AddValue(element.InstanceDataStepRate);
					}
					size = Dx12StreamSubobjectSize<D3D12_INPUT_LAYOUT_DESC>();
				} break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING: {
					const auto& viewInstancing = Dx12StreamValue<D3D12_VIEW_INSTANCING_DESC>(subobject);
					hash.AddValue(viewInstancing.ViewInstanceCount);
					for (UINT index = 0; index < viewInstancing.ViewInstanceCount; ++index) {
						hash.AddValue(viewInstancing.pViewInstanceLocations[index].ViewportArrayIndex);
						hash.AddValue(viewInstancing.pViewInstanceLocations[index].RenderTargetArrayIndex);
					}
					hash.AddValue(viewInstancing.Flags);
					size = Dx12StreamSubobjectSize<D3D12_VIEW_INSTANCING_DESC>();
				} break;
				// Structs of 4-byte fields: no padding, so their bytes are their content.
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK: plain(static_cast<const UINT*>(nullptr)); break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER: plain(static_cast<const D3D12_RASTERIZER_DESC*>(nullptr)); break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER1: plain(static_cast<const D3D12_RASTERIZER_DESC1*>(nullptr)); break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER2: plain(static_cast<const D3D12_RASTERIZER_DESC2*>(nullptr)); break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE: plain(static_cast<const D3D12_INDEX_BUFFER_STRIP_CUT_VALUE*>(nullptr)); break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY: plain(static_cast<const D3D12_PRIMITIVE_TOPOLOGY_TYPE*>(nullptr)); break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS: plain(static_cast<const D3D12_RT_FORMAT_ARRAY*>(nullptr)); break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT: plain(static_cast<const DXGI_FORMAT*>(nullptr)); break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC: plain(static_cast<const DXGI_SAMPLE_DESC*>(nullptr)); break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_NODE_MASK: plain(static_cast<const UINT*>(nullptr)); break;
				case D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_FLAGS: plain(static_cast<const D3D12_PIPELINE_STATE_FLAGS*>(nullptr)); break;
				default:
					return false;
				}
				offset += size;
			}
			key = hash.Value();
			return true;
		}

		// Creates a PSO through the open pipeline cache, if any: loads it by key, or compiles and stores it.
		static HRESULT Dx12CreatePipelineStateThroughCache(Dx12Device* impl, const D3D12_PIPELINE_STATE_STREAM_DESC& stream, ComPtr<ID3D12PipelineState>& pso) noexcept {
			auto& state = impl->pipelineCache;
			const std::shared_lock lock(state.mutex);
			uint64_t key = 0;
			if (!state.library || !Dx12PipelineStreamKey(stream, key)) {
				return impl->pNativeDevice->CreatePipelineState(&stream, IID_PPV_ARGS(&pso));
			}
			wchar_t name[24]{};
			std::swprintf(name, std::size(name), L"BRPC%016llX", static_cast<unsigned long long>(key));
			bool stored = false;
			{
				const std::lock_guard keysLock(state.keysMutex);
				stored = state.keys.contains(key);
			}
			using Clock = std::chrono::steady_clock;
			const auto since = [](Clock::time_point start) {
				return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count());
			};
			const auto start = Clock::now();
			if (stored) {
				D3D12_PIPELINE_STATE_STREAM_DESC loadStream = stream;
				const std::lock_guard stripe(state.keyStripes[key % state.keyStripes.size()]);
				// A description that differs from the stored one under the same key fails here and is compiled below.
				if (SUCCEEDED(state.library->LoadPipeline(name, &loadStream, IID_PPV_ARGS(&pso)))) {
					state.counters.Count(true, since(start));
					return S_OK;
				}
			}
			const HRESULT hr = impl->pNativeDevice->CreatePipelineState(&stream, IID_PPV_ARGS(&pso));
			if (FAILED(hr)) {
				return hr;
			}
			state.counters.Count(false, since(start));
			if (stored) {
				return S_OK;
			}
			// Another thread may store the same key first; then this store fails and the pipeline is already cached.
			if (SUCCEEDED(state.library->StorePipeline(name, pso.Get()))) {
				const std::lock_guard keysLock(state.keysMutex);
				state.keys.insert(key);
				++state.counters.added;
			}
			return S_OK;
		}

		static detail::PipelineCacheIdentity Dx12PipelineCacheIdentity(const Dx12Device* impl) noexcept {
			detail::PipelineCacheIdentity identity{};
			identity.backend = static_cast<uint32_t>(Backend::D3D12);
			if (impl->adapter) {
				DXGI_ADAPTER_DESC1 desc{};
				if (SUCCEEDED(impl->adapter->GetDesc1(&desc))) {
					identity.vendorId = desc.VendorId;
					identity.deviceId = desc.DeviceId;
				}
				LARGE_INTEGER driverVersion{};
				if (SUCCEEDED(impl->adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driverVersion))) {
					identity.driverVersion = static_cast<uint64_t>(driverVersion.QuadPart);
				}
			}
			return identity;
		}

		// Drops the open library without saving it. The caller holds the cache's lock exclusively.
		static void Dx12ClosePipelineCacheLocked(Dx12Device* impl) noexcept {
			auto& state = impl->pipelineCache;
			state.library.Reset();
			if (!state.blob.empty()) {
				try {
					state.closedBlobs.push_back(std::move(state.blob));
				} catch (...) {
					// Out of memory: the view stays in place, and a new library replaces it.
				}
			}
			state.blob.Close();
			{
				const std::lock_guard keysLock(state.keysMutex);
				state.keys.clear();
			}
			state.path.clear();
			state.use.Close();
			state.rewritePending = false;
			state.counters.Reset(PipelineCacheLoadResult::Off, 0);
		}

		static Result Dx12OpenPipelineCache(Dx12Device* impl, const char* path) noexcept {
			if (!impl || !impl->pNativeDevice) {
				RHI_FAIL(Result::InvalidArgument);
			}
			auto& state = impl->pipelineCache;
			// A running save writes its file before the cache changes, so a caller that closes the cache can then delete the file.
			const std::lock_guard saveLock(state.saveMutex);
			const std::unique_lock lock(state.mutex);
			Dx12ClosePipelineCacheLocked(impl);
			if (!path || !*path) {
				return Result::Ok;
			}
			try {
				state.identity = Dx12PipelineCacheIdentity(impl);
				(void)state.use.Open(path);
				// A library cannot drop entries, and the whole file stays mapped while it is open. So a file past a cap is not read
				// (BASICRHI_DX12_PIPELINE_CACHE_MAX_MB, 0 for none). The driver's own disk cache helps that start's builds.
				constexpr uint64_t kDefaultCacheMegabytes = 512;
				const uint64_t capBytes = detail::PipelineCacheCapBytes("BASICRHI_DX12_PIPELINE_CACHE_MAX_MB", kDefaultCacheMegabytes);
				const uint64_t fileBytes = detail::PipelineCacheFileBytes(path);
				const bool overCap = fileBytes > capBytes;
				PipelineCacheLoadResult load = overCap ? PipelineCacheLoadResult::Empty : state.blob.Open(path, state.identity);
				// The payload: a key count, the keys, then the serialized library.
				size_t libraryOffset = 0;
				if (load == PipelineCacheLoadResult::Loaded) {
					uint64_t keyCount = 0;
					if (state.blob.size() >= sizeof(keyCount)) {
						std::memcpy(&keyCount, state.blob.data(), sizeof(keyCount));
					}
					if (state.blob.size() < sizeof(keyCount) || keyCount > (state.blob.size() - sizeof(keyCount)) / sizeof(uint64_t)) {
						load = PipelineCacheLoadResult::Corrupt;
						state.blob.Close();
					} else {
						libraryOffset = sizeof(keyCount) + static_cast<size_t>(keyCount) * sizeof(uint64_t);
						std::vector<uint64_t> keys(static_cast<size_t>(keyCount));
						std::memcpy(keys.data(), state.blob.data() + sizeof(keyCount), keys.size() * sizeof(uint64_t));
						const std::lock_guard keysLock(state.keysMutex);
						state.keys.insert(keys.begin(), keys.end());
					}
				}
				const size_t libraryBytes = state.blob.size() - libraryOffset;
				HRESULT hr = impl->pNativeDevice->CreatePipelineLibrary(libraryBytes ? state.blob.data() + libraryOffset : nullptr, libraryBytes,
					IID_PPV_ARGS(&state.library));
				if (FAILED(hr) && libraryBytes) {
					// The runtime checks the driver and adapter too.
					load = (hr == D3D12_ERROR_DRIVER_VERSION_MISMATCH || hr == D3D12_ERROR_ADAPTER_NOT_FOUND) ? PipelineCacheLoadResult::Stale : PipelineCacheLoadResult::Corrupt;
					state.blob.Close();
					{
						const std::lock_guard keysLock(state.keysMutex);
						state.keys.clear();
					}
					hr = impl->pNativeDevice->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&state.library));
				}
				if (FAILED(hr)) {
					state.library.Reset();
					state.counters.Reset(PipelineCacheLoadResult::Unsupported, 0);
					spdlog::warn("DX12 pipeline cache: CreatePipelineLibrary failed (hr=0x{:08X}); pipelines are not cached", static_cast<uint32_t>(hr));
					return ToRHI(hr);
				}
				state.path = path;
				state.counters.Reset(load, state.blob.size());
				state.rewritePending = overCap;
				if (overCap) {
					state.counters.skippedBytes = fileBytes;
					spdlog::info("DX12 pipeline cache '{}': not read ({} MB, over its {} MB cap): it starts empty and the next save rewrites it with "
						"this session's pipelines (BASICRHI_DX12_PIPELINE_CACHE_MAX_MB)", path, fileBytes >> 20, capBytes >> 20);
				} else {
					spdlog::info("DX12 pipeline cache '{}': {} ({} bytes)", path, detail::PipelineCacheLoadName(load), state.blob.size());
				}
				return Result::Ok;
			} catch (...) {
				Dx12ClosePipelineCacheLocked(impl);
				RHI_FAIL(Result::OutOfMemory);
			}
		}

		static Result Dx12SavePipelineCache(Dx12Device* impl) noexcept {
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}
			auto& state = impl->pipelineCache;
			// One save at a time; the file write runs after the exclusive lock is dropped, so pipeline creation waits only for
			// the serialization.
			const std::lock_guard saveLock(state.saveMutex);
			std::vector<uint8_t> data;
			std::string path;
			detail::PipelineCacheIdentity identity{};
			uint64_t added = 0;
			try {
				const std::unique_lock lock(state.mutex);
				if (!state.library) {
					return Result::Ok;
				}
				added = state.counters.added.exchange(0);
				if (added == 0 && !state.rewritePending) {
					return Result::Ok;
				}
				// Stores take the shared lock, so the keys and the library are consistent here.
				const uint64_t keyCount = state.keys.size();
				const size_t libraryOffset = sizeof(keyCount) + static_cast<size_t>(keyCount) * sizeof(uint64_t);
				data.resize(libraryOffset + state.library->GetSerializedSize());
				std::memcpy(data.data(), &keyCount, sizeof(keyCount));
				size_t keyOffset = sizeof(keyCount);
				for (const uint64_t key : state.keys) {
					std::memcpy(data.data() + keyOffset, &key, sizeof(key));
					keyOffset += sizeof(key);
				}
				if (const HRESULT hr = state.library->Serialize(data.data() + libraryOffset, data.size() - libraryOffset); FAILED(hr)) {
					state.counters.added += added;
					spdlog::warn("DX12 pipeline cache '{}': Serialize failed (hr=0x{:08X})", state.path, static_cast<uint32_t>(hr));
					return ToRHI(hr);
				}
				path = state.path;
				identity = state.identity;
			} catch (...) {
				state.counters.added += added;
				RHI_FAIL(Result::OutOfMemory);
			}
			if (const Result written = detail::WritePipelineCacheFile(path.c_str(), identity, data.data(), data.size()); written != Result::Ok) {
				state.counters.added += added;
				spdlog::warn("DX12 pipeline cache '{}': save failed", path);
				return written;
			}
			state.rewritePending = false;
			state.counters.savedBytes = data.size();
			++state.counters.saves;
			return Result::Ok;
		}

		static Result d_openPipelineCache(Device* d, const char* path) noexcept {
			return Dx12OpenPipelineCache(d ? static_cast<Dx12Device*>(d->impl) : nullptr, path);
		}

		static Result d_savePipelineCache(Device* d) noexcept {
			return Dx12SavePipelineCache(d ? static_cast<Dx12Device*>(d->impl) : nullptr);
		}

		static Result d_getPipelineCacheStats(const Device* d, PipelineCacheStats& out) noexcept {
			const auto* impl = d ? static_cast<const Dx12Device*>(d->impl) : nullptr;
			out = {};
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}
			impl->pipelineCache.counters.Fill(out);
			return Result::Ok;
		}

		// D3D12 stores every format as itself.
		static Result d_queryFormatSupport(const Device* d, Format format, FormatSupport& out) noexcept {
			const auto* impl = d ? static_cast<const Dx12Device*>(d->impl) : nullptr;
			out = {};
			if (!impl || !impl->pNativeDevice) {
				RHI_FAIL(Result::InvalidArgument);
			}
			D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ ToDxgi(format) };
			if (support.Format == DXGI_FORMAT_UNKNOWN ||
				FAILED(impl->pNativeDevice->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)))) {
				return Result::Ok;
			}
			uint32_t usage = FU_None;
			// A shader resource view needs loads, not sampling: integer formats are loaded only (D3D11 binds them as SRVs too).
			if (support.Support1 & (D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE | D3D12_FORMAT_SUPPORT1_SHADER_LOAD)) {
				usage |= FU_ShaderResource;
			}
			if (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) {
				usage |= FU_UnorderedAccess;
				if (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) {
					usage |= FU_UnorderedLoad;
				}
			}
			if (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) {
				usage |= FU_RenderTarget;
			}
			if (support.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL) {
				usage |= FU_DepthStencil;
			}
			out.usage = usage;
			out.backendFormat = static_cast<uint32_t>(support.Format);
			return Result::Ok;
		}

		static Result d_createPipelineFromStream(Device* d,
			const PipelineStreamItem* items,
			uint32_t count,
			PipelinePtr& out) noexcept
		{
			auto* dimpl = static_cast<Dx12Device*>(d->impl);
			const SubobjRayTracingPipeline* rtPipeline = nullptr;
			for (uint32_t i = 0; i < count; ++i) {
				if (items[i].type == PsoSubobj::RayTracingPipeline) {
					if (rtPipeline || !items[i].data || items[i].size != sizeof(SubobjRayTracingPipeline)) {
						RHI_FAIL(Result::InvalidArgument);
					}
					rtPipeline = static_cast<const SubobjRayTracingPipeline*>(items[i].data);
				}
			}
			if (rtPipeline) {
				if (count != 1) {
					RHI_FAIL(Result::InvalidArgument);
				}
				return Dx12CreateRayTracingPipeline(d, *rtPipeline, out);
			}

			// Collect RHI subobjects
			ID3D12RootSignature* root = nullptr;
			D3D12_SHADER_BYTECODE cs{}, vs{}, ps{}, as{}, ms{};
			bool hasCS = false, hasGfx = false;

			auto rast = CD3DX12_RASTERIZER_DESC(D3D12_DEFAULT);
			auto blend = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
			auto depth = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
			D3D12_RT_FORMAT_ARRAY rtv{};
			rtv.NumRenderTargets = 0;
			DXGI_FORMAT dsv = DXGI_FORMAT_UNKNOWN;
			DXGI_SAMPLE_DESC sample{ 1,0 };
			D3D12_PRIMITIVE_TOPOLOGY_TYPE primitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_UNDEFINED;
			PrimitiveTopology primitiveTopology = PrimitiveTopology::TriangleList;
			std::vector<D3D12_INPUT_ELEMENT_DESC> inputLayout;
			D3D12_INPUT_LAYOUT_DESC inputLayoutDesc{ nullptr, 0 };

			bool hasRast = false, hasBlend = false, hasDepth = false, hasRTV = false, hasDSV = false, hasSample = false, hasInputLayout = false, hasPrimitiveTopology = false;
			UINT sampleMask = UINT_MAX;  // the stream's default when no mask subobject is pushed
			bool readsBlendFactor = false;

			for (uint32_t i = 0; i < count; i++) {
				switch (items[i].type) {
				case PsoSubobj::Layout: {
					auto& L = *static_cast<const SubobjLayout*>(items[i].data);
					auto* pl = dimpl->pipelineLayouts.get(L.layout);
					if (!pl || !pl->root) {
						spdlog::error("DX12 pipeline creation: invalid pipeline layout or missing native root signature");
						RHI_FAIL(Result::InvalidArgument);
					}
					root = pl->root.Get();
				} break;
				case PsoSubobj::Shader: {
					auto& S = *static_cast<const SubobjShader*>(items[i].data);
					Dx12TrackLocalShaderEntryPoint(dimpl, S);
					D3D12_SHADER_BYTECODE bc{ S.bytecode.data, S.bytecode.size };
					switch (S.stage) {
					case ShaderStage::Compute: cs = bc; hasCS = true; break;
					case ShaderStage::Vertex: vs = bc; hasGfx = true; break;
					case ShaderStage::Pixel: ps = bc; hasGfx = true; break;
					case ShaderStage::Task: as = bc; hasGfx = true; break;
					case ShaderStage::Mesh: ms = bc; hasGfx = true; break;
					case ShaderStage::RayGen:
					case ShaderStage::Miss:
					case ShaderStage::ClosestHit:
					case ShaderStage::AnyHit:
					case ShaderStage::Intersection:
					case ShaderStage::Callable:
					case ShaderStage::AllRayTracing:
						spdlog::error("DX12 pipeline creation: ray tracing shader stages require an RT pipeline subobject");
						RHI_FAIL(Result::Unsupported);
						break;
					case ShaderStage::AllGraphics:
						spdlog::error("DX12 pipeline creation: invalid shader stage 'AllGraphics'");
						RHI_FAIL(Result::InvalidArgument);
						break;
					case ShaderStage::All:
						spdlog::error("DX12 pipeline creation: invalid shader stage 'All'");
						RHI_FAIL(Result::InvalidArgument);
						break;
					}
				} break;
				case PsoSubobj::Rasterizer: {
					hasRast = true;
					auto& R = *static_cast<const SubobjRaster*>(items[i].data);
					rast.FillMode = ToDX(R.rs.fill);
					rast.CullMode = ToDX(R.rs.cull);
					rast.FrontCounterClockwise = R.rs.frontCCW;
					rast.DepthBias = static_cast<int>(R.rs.depthBias);
					rast.DepthBiasClamp = R.rs.depthBiasClamp;
					rast.SlopeScaledDepthBias = R.rs.slopeScaledDepthBias;
					rast.DepthClipEnable = R.rs.depthClip;
				} break;
				case PsoSubobj::Blend: {
					hasBlend = true;
					auto& B = *static_cast<const SubobjBlend*>(items[i].data);
					blend = CD3DX12_BLEND_DESC(D3D12_DEFAULT);
					blend.AlphaToCoverageEnable = B.bs.alphaToCoverage;
					blend.IndependentBlendEnable = B.bs.independentBlend;
					sampleMask = B.bs.sampleMask;
					for (uint32_t a = 0; a < B.bs.numAttachments && a < 8; a++) {
						const auto& src = B.bs.attachments[a];
						auto& dst = blend.RenderTarget[a];
						// A logic op replaces blending on every attachment, as on Vulkan.
						dst.BlendEnable = src.enable && !B.bs.logicOpEnable;
						dst.LogicOpEnable = B.bs.logicOpEnable;
						dst.LogicOp = ToDX(B.bs.logicOp);
						dst.RenderTargetWriteMask = src.writeMask;
						dst.BlendOp = ToDX(src.colorOp);
						dst.SrcBlend = ToDX(src.srcColor);
						dst.DestBlend = ToDX(src.dstColor);
						dst.BlendOpAlpha = ToDX(src.alphaOp);
						dst.SrcBlendAlpha = ToDX(src.srcAlpha);
						dst.DestBlendAlpha = ToDX(src.dstAlpha);
						// MIN and MAX ignore their factors, and the debug layer warns about any but ONE (D3D11 descriptions carry others).
						const auto ignoresFactors = [](D3D12_BLEND_OP a_op) { return a_op == D3D12_BLEND_OP_MIN || a_op == D3D12_BLEND_OP_MAX; };
						if (ignoresFactors(dst.BlendOp)) {
							dst.SrcBlend = D3D12_BLEND_ONE;
							dst.DestBlend = D3D12_BLEND_ONE;
						}
						if (ignoresFactors(dst.BlendOpAlpha)) {
							dst.SrcBlendAlpha = D3D12_BLEND_ONE;
							dst.DestBlendAlpha = D3D12_BLEND_ONE;
						}
						// Without independent blend only render target 0 is read.
						if (dst.BlendEnable && (a == 0 || B.bs.independentBlend)) {
							readsBlendFactor = readsBlendFactor ||
								DxBlendIsConstant(dst.SrcBlend) || DxBlendIsConstant(dst.DestBlend) ||
								DxBlendIsConstant(dst.SrcBlendAlpha) || DxBlendIsConstant(dst.DestBlendAlpha);
						}
					}
				} break;
				case PsoSubobj::DepthStencil: {
					hasDepth = true;
					auto& D = *static_cast<const SubobjDepth*>(items[i].data);
					depth = CD3DX12_DEPTH_STENCIL_DESC(D3D12_DEFAULT);
					depth.DepthEnable = D.ds.depthEnable;
					depth.DepthWriteMask = D.ds.depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
					depth.DepthFunc = ToDX(D.ds.depthFunc);
					depth.StencilEnable = D.ds.stencilEnable;
					depth.StencilReadMask = D.ds.stencilReadMask;
					depth.StencilWriteMask = D.ds.stencilWriteMask;
					auto toDx = [](const StencilFaceState& face) {
						return D3D12_DEPTH_STENCILOP_DESC{ ToDX(face.failOp), ToDX(face.depthFailOp), ToDX(face.passOp), ToDX(face.func) };
					};
					depth.FrontFace = toDx(D.ds.front);
					depth.BackFace = toDx(D.ds.back);
				} break;
				case PsoSubobj::RTVFormats: {
					hasRTV = true;
					auto& R = *static_cast<const SubobjRTVs*>(items[i].data);
					rtv.NumRenderTargets = R.rt.count;
					for (uint32_t k = 0; k < R.rt.count && k < 8; k++) rtv.RTFormats[k] = ToDxgi(R.rt.formats[k]);
				} break;
				case PsoSubobj::DSVFormat: {
					hasDSV = true;
					auto& Z = *static_cast<const SubobjDSV*>(items[i].data);
					dsv = ToDxgi(Z.dsv);
				} break;
				case PsoSubobj::Sample: {
					hasSample = true;
					auto& S = *static_cast<const SubobjSample*>(items[i].data);
					sample = { S.sd.count, S.sd.quality };
				} break;
				case PsoSubobj::InputLayout: {
					hasInputLayout = true;
					ToDx12InputLayout(static_cast<const SubobjInputLayout*>(items[i].data)->il, inputLayout);
					inputLayoutDesc = { inputLayout.data(), static_cast<uint32_t>(inputLayout.size()) };
				} break;
				case PsoSubobj::PrimitiveTopology: {
					hasPrimitiveTopology = true;
					auto& T = *static_cast<const SubobjPrimitiveTopology*>(items[i].data);
					primitiveTopologyType = ToDXTopologyType(T.pt);
					primitiveTopology = T.pt;
				} break;
				case PsoSubobj::Flags: {
					break;
				}
				case PsoSubobj::RayTracingPipeline: {
					RHI_FAIL(Result::InvalidArgument);
				} break;
				}
			}

			// Validate & decide kind
			if (hasCS && hasGfx) {
				spdlog::error("DX12 pipeline creation: cannot mix compute and graphics shaders in one PSO");
				RHI_FAIL(Result::InvalidArgument);
			}
			if (!hasCS && !hasGfx) {
				spdlog::error("DX12 pipeline creation: no shaders specified");
				RHI_FAIL(Result::InvalidArgument);
			}
			const bool isCompute = hasCS;

			PsoStreamBuilder sb;
			sb.push(SO_RootSignature{ .Value = root });

			if (hasCS) {
				sb.push(SO_CS{ .Value = cs });
			}
			else {
				if (!hasPrimitiveTopology) {
					primitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
					spdlog::warn("DX12 graphics PSO created without explicit primitive topology; defaulting to TRIANGLE topology type");
				}
				sb.push(SO_PrimTopology{ .Value = primitiveTopologyType });
				if (as.pShaderBytecode) sb.push(SO_AS{ .Value = as });
				if (ms.pShaderBytecode) sb.push(SO_MS{ .Value = ms });
				if (vs.pShaderBytecode) sb.push(SO_VS{ .Value = vs });
				if (ps.pShaderBytecode) sb.push(SO_PS{ .Value = ps });

				// BASICRHI_DX12_TEST_NO_DEPTH=1 (a diagnostic): every graphics pipeline without depth, stencil or culling, to tell a
				// draw its depth or stencil test rejects from one that never rasterizes.
				static const bool testNoDepth = [] { const char* v = std::getenv("BASICRHI_DX12_TEST_NO_DEPTH"); return v && *v == '1'; }();
				if (testNoDepth && !isCompute) {
					rast.CullMode = D3D12_CULL_MODE_NONE;
					depth.DepthEnable = FALSE;
					depth.StencilEnable = FALSE;
				}
				if (hasRast) sb.push(SO_Rasterizer{ .Value = rast });
				if (hasBlend) sb.push(SO_Blend{ .Value = blend });
				if (hasDepth) sb.push(SO_DepthStencil{ .Value = depth });
				if (hasRTV) sb.push(SO_RtvFormats{ .Value = rtv });
				if (hasDSV) sb.push(SO_DsvFormat{ .Value = dsv });
				if (hasSample) sb.push(SO_SampleDesc{ .Value = sample });
				if (sampleMask != UINT_MAX) sb.push(SO_SampleMask{ .Value = sampleMask });
				if (hasInputLayout) sb.push(SO_InputLayout{ .Value = inputLayoutDesc });
			}
			auto sd = sb.desc();

			UINT64 infoQueueStart = 0;
			ComPtr<ID3D12InfoQueue> infoQueue;
			if (SUCCEEDED(dimpl->pNativeDevice->QueryInterface(IID_PPV_ARGS(&infoQueue))) && infoQueue) {
				infoQueueStart = infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
			}

			ComPtr<ID3D12PipelineState> pso;
			if (const auto hr = Dx12CreatePipelineStateThroughCache(dimpl, sd, pso); FAILED(hr)) {
				spdlog::error(
					"DX12 CreatePipelineState failed: hr=0x{:08X}, isCompute={}, hasCS={}, hasGfx={}, hasVS={}, hasPS={}, hasAS={}, hasMS={}, rootSet={}, topologyType={}, rtvCount={}, rtv0=0x{:X}, dsv=0x{:X}, sampleCount={}, sampleQuality={}, hasDepth={}, depthEnable={}, depthWrite={}, streamSize={}",
					static_cast<uint32_t>(hr),
					isCompute,
					hasCS,
					hasGfx,
					vs.pShaderBytecode != nullptr,
					ps.pShaderBytecode != nullptr,
					as.pShaderBytecode != nullptr,
					ms.pShaderBytecode != nullptr,
					root != nullptr,
					static_cast<uint32_t>(primitiveTopologyType),
					rtv.NumRenderTargets,
					static_cast<uint32_t>(rtv.RTFormats[0]),
					static_cast<uint32_t>(dsv),
					sample.Count,
					sample.Quality,
					hasDepth,
					depth.DepthEnable,
					depth.DepthWriteMask == D3D12_DEPTH_WRITE_MASK_ALL,
					sd.SizeInBytes);
				Dx12LogInfoQueueMessagesSince(dimpl->pNativeDevice.Get(), infoQueueStart, 16);
				RHI_FAIL(ToRHI(hr));
			}

			Dx12Pipeline pipeline(pso, isCompute, dimpl);
			pipeline.topology = isCompute ? PrimitiveTopology::Unknown : primitiveTopology;
			pipeline.readsStencilRef = !isCompute && hasDepth && depth.StencilEnable;
			pipeline.readsBlendFactor = !isCompute && readsBlendFactor;
			auto handle = dimpl->pipelines.alloc(std::move(pipeline));
			if (dimpl->capture.enabled.load(std::memory_order_relaxed)) {
				auto info = std::make_shared<rhi::dx12::PipelineCaptureInfo>();
				const auto bytes = [](const D3D12_SHADER_BYTECODE& a_code) {
					const auto* data = static_cast<const uint8_t*>(a_code.pShaderBytecode);
					return data ? std::vector<uint8_t>(data, data + a_code.BytecodeLength) : std::vector<uint8_t>{};
				};
				info->vs = bytes(vs);
				info->ps = bytes(ps);
				info->cs = bytes(cs);
				info->otherStages = as.pShaderBytecode || ms.pShaderBytecode;
				info->rootSignature = root;
				static_assert(sizeof(D3D12_RASTERIZER_DESC) <= sizeof(info->rasterizer) && sizeof(D3D12_DEPTH_STENCIL_DESC) <= sizeof(info->depthStencil) &&
					sizeof(D3D12_BLEND_DESC) <= sizeof(info->blend));
				std::memcpy(info->rasterizer, &rast, sizeof(rast));
				std::memcpy(info->depthStencil, &depth, sizeof(depth));
				std::memcpy(info->blend, &blend, sizeof(blend));
				info->rtvCount = rtv.NumRenderTargets;
				for (uint32_t k = 0; k < 8; ++k)
					info->rtvFormats[k] = static_cast<uint32_t>(rtv.RTFormats[k]);
				info->dsvFormat = static_cast<uint32_t>(dsv);
				info->sampleCount = sample.Count;
				info->sampleQuality = sample.Quality;
				info->sampleMask = sampleMask;
				info->topologyType = static_cast<uint32_t>(primitiveTopologyType);
				for (const auto& element : inputLayout)
					info->inputs.push_back({ element.SemanticName ? element.SemanticName : "", element.SemanticIndex, static_cast<uint32_t>(element.Format), element.InputSlot,
						element.AlignedByteOffset, static_cast<uint32_t>(element.InputSlotClass), element.InstanceDataStepRate });
				std::lock_guard lock(dimpl->capture.mutex);
				dimpl->capture.pipelines[(uint64_t(handle.generation) << 32) | handle.index] = std::move(info);
			}
			Pipeline ret(handle);
			ret.vt = &g_psovt;
			ret.impl = dimpl;

			out = MakePipelinePtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}

		// ---- Kept list check (BASICRHI_KEPT_LIST_CHECK) ----
		// A list submitted again without a reset runs what its recording baked in: the native resources its handles named then, the
		// render target and depth descriptors it copied, and the heap slots it reads. The graph host's thread notes them while it
		// records (its inline late lists, the ones ORG keeps). A stall or lost-device report then compares the stuck submission's kept
		// lists with what happened since each was closed: resources freed, handles naming other resources, and slots written again.
		// Nothing is compared at submission, which would change the submission's timing.

		static int Dx12KeptListCheckMode() noexcept {
			static const int mode = [] {
				char value[16]{};
				const DWORD n = GetEnvironmentVariableA("BASICRHI_KEPT_LIST_CHECK", value, sizeof(value));
				if (n && n < sizeof(value))
					return std::atoi(value);
				// Also BASICRHI_DX12_SUBMIT_LOG=1k (the submit log with the check), for test labs whose schema lacks the switch.
				const DWORD m = GetEnvironmentVariableA("BASICRHI_DX12_SUBMIT_LOG", value, sizeof(value));
				return m && m < sizeof(value) && value[0] == '1' && std::strchr(value, 'k') ? 1 : 0;
			}();
			return mode;
		}

		struct Dx12KeptCheckState {
			struct Placement {
				ID3D12Heap* heap = nullptr;
				uint64_t offset = 0, size = 0, seq = 0;
				ID3D12Resource* res = nullptr;
				std::string name;
			};
			struct Freed {
				ResourceHandle handle{};
				ID3D12Resource* res = nullptr;
				uint64_t seq = 0;
				std::string name;
			};
			struct Slot {
				uint64_t seq = 0;
				ID3D12Resource* res = nullptr;
				const char* kind = "";
			};
			// Every event bumps it. A list closed at count c sees the events numbered above c.
			std::atomic<uint64_t> seq{ 1 };
			// The numbers of the last placement or free, and of the last slot write: a check skips what has not moved.
			std::atomic<uint64_t> resourceSeq{ 0 }, slotSeq{ 0 };
			std::mutex mutex;
			std::deque<Placement> placements;  // the last kKept placements
			std::deque<Freed> freed;           // the last kKept frees
			std::unordered_map<SIZE_T, Slot> slots;  // by descriptor CPU address
			static constexpr size_t kKept = 16384;
		};
		// The threads that recorded a list later submitted again without a reset. The check notes only lists recorded on them: ORG
		// records its kept lists on a few threads. Noting every list would slow the recording workers enough to change the timing.
		// A thread is learned at the first resubmission of a list it recorded, so its later recordings are noted.
		static constexpr size_t kDx12KeptThreads = 32;
		static std::atomic<DWORD> g_dx12KeptThreads[kDx12KeptThreads]{};
		static bool Dx12KeptNotes() noexcept {
			if (Dx12KeptListCheckMode() <= 0)
				return false;
			const DWORD self = GetCurrentThreadId();
			for (const auto& thread : g_dx12KeptThreads)
				if (thread.load(std::memory_order_relaxed) == self)
					return true;
			return false;
		}
		static void Dx12KeptLearnThread(DWORD a_thread) noexcept {
			if (!a_thread)
				return;
			for (auto& thread : g_dx12KeptThreads) {
				DWORD expected = thread.load(std::memory_order_relaxed);
				if (expected == a_thread)
					return;
				if (expected == 0 && thread.compare_exchange_strong(expected, a_thread, std::memory_order_relaxed)) {
					spdlog::info("BasicRHI kept list check: noting the lists recorded on thread {}", a_thread);
					return;
				}
				if (expected == a_thread)
					return;
			}
		}

		static Dx12KeptCheckState& Dx12KeptCheck() noexcept {
			static Dx12KeptCheckState state;
			return state;
		}

		static std::string Dx12KeptName(ID3D12Object* a_object) noexcept {
			if (!a_object)
				return "(null)";
			wchar_t name[128]{};
			UINT size = sizeof(name) - sizeof(wchar_t);
			if (FAILED(a_object->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, name)) || size == 0)
				return "(unnamed)";
			std::string out;
			for (const wchar_t* c = name; *c; ++c)
				out.push_back(*c < 128 ? static_cast<char>(*c) : '?');
			return out;
		}

		static std::string Dx12KeptResourceName(const Dx12Resource& a_resource) noexcept {
			try {
				if (a_resource.packed)
					return a_resource.name.empty() ? std::string("(packed, unnamed)") : a_resource.name;
			} catch (...) {
			}
			return Dx12KeptName(a_resource.res.Get());
		}

		/** @brief Notes a resource placed in a heap (or packed into one) at [offset, offset + size). */
		static void Dx12KeptNotePlacement(Dx12Resource& a_resource, ID3D12Heap* a_heap, uint64_t a_offset, uint64_t a_size) noexcept {
			a_resource.placedHeap = a_heap;
			a_resource.placedOffset = a_offset;
			a_resource.placedSize = a_size;
			if (Dx12KeptListCheckMode() <= 0)
				return;
			auto& check = Dx12KeptCheck();
			try {
				std::lock_guard lock(check.mutex);
				const uint64_t at = check.seq.fetch_add(1, std::memory_order_acq_rel) + 1;
				check.placements.push_back({ a_heap, a_offset, a_size, at, a_resource.res.Get(), Dx12KeptResourceName(a_resource) });
				check.resourceSeq.store(at, std::memory_order_release);
				if (check.placements.size() > Dx12KeptCheckState::kKept)
					check.placements.pop_front();
			} catch (...) {
			}
		}

		/** @brief Notes a resource freed (its handle goes). */
		static void Dx12KeptNoteFreed(Dx12Device* a_impl, ResourceHandle a_handle) noexcept {
			if (Dx12KeptListCheckMode() <= 0 || !a_impl)
				return;
			auto* resource = a_impl->resources.get(a_handle);
			if (!resource)
				return;
			auto& check = Dx12KeptCheck();
			try {
				std::lock_guard lock(check.mutex);
				const uint64_t at = check.seq.fetch_add(1, std::memory_order_acq_rel) + 1;
				check.freed.push_back({ a_handle, resource->res.Get(), at, Dx12KeptResourceName(*resource) });
				check.resourceSeq.store(at, std::memory_order_release);
				if (check.freed.size() > Dx12KeptCheckState::kKept)
					check.freed.pop_front();
			} catch (...) {
			}
		}

		/** @brief Notes a descriptor written at a CPU address (a view made, or descriptors copied there). */
		static void Dx12KeptNoteSlot(SIZE_T a_cpu, ID3D12Resource* a_resource, const char* a_kind) noexcept {
			if (Dx12KeptListCheckMode() <= 0)
				return;
			auto& check = Dx12KeptCheck();
			try {
				std::lock_guard lock(check.mutex);
				const uint64_t at = check.seq.fetch_add(1, std::memory_order_acq_rel) + 1;
				check.slots[a_cpu] = { at, a_resource, a_kind };
				check.slotSeq.store(at, std::memory_order_release);
			} catch (...) {
			}
		}

		/** @brief Runs a driver allocation; out of memory while frees wait in the deferred queue, frees them and runs it once more. */
		template <class F>
		static HRESULT Dx12AllocateWithRetry(Dx12Device* a_impl, F&& a_allocate) noexcept {
			HRESULT hr = a_allocate();
			if (hr == E_OUTOFMEMORY && a_impl->deferredFrees.FreeAll() > 0) hr = a_allocate();
			return hr;
		}
		static void Dx12ReleaseViewRef(Dx12Device* impl, ResourceHandle handle) noexcept;
		/** @brief The segment group a committed resource's memory counts in. */
		static MemorySegmentGroup Dx12CommittedGroup(ID3D12Resource* a_resource) noexcept {
			D3D12_HEAP_PROPERTIES props{};
			D3D12_HEAP_FLAGS flags{};
			if (!a_resource || FAILED(a_resource->GetHeapProperties(&props, &flags))) return MemorySegmentGroup::Local;
			return Dx12LiveKind(props) == static_cast<uint32_t>(LiveMemoryKind::System) ? MemorySegmentGroup::NonLocal : MemorySegmentGroup::Local;
		}
		/**
		 * @brief Queues the release of an object that owns driver memory while the device defers frees (Device::SetDeferredFrees).
		 * Takes the reference and the ledger token on success; on false the caller releases them as before.
		 */
		static bool Dx12DeferRelease(Dx12Device* a_impl, IUnknown* a_object, std::shared_ptr<void>& a_token, uint64_t a_bytes,
			MemorySegmentGroup a_group, const char* a_site, const char* a_name) noexcept {
			if (!a_object || !a_impl->deferredFrees.On()) return false;
			detail::DeferredFreeQueue::Entry entry;
			entry.object = a_object;
			entry.token = a_token;
			entry.bytes = a_bytes;
			entry.group = a_group;
			entry.site = a_site;
			entry.SetName(a_name);
			if (!a_impl->deferredFrees.Push(std::move(entry))) return false;
			a_token.reset();
			Dx12NoteMemoryEvent("defer", a_site, a_bytes, a_name);
			return true;
		}
		/** @brief The queue's release of one entry: the last reference, zoned and messaged as an inline release is. */
		static void Dx12FreeDeferred(void*, detail::DeferredFreeQueue::Entry& entry) noexcept {
			ZoneScopedN("RHI.DX12.ReleaseDeferred");
			ZoneValue(entry.bytes);
			ZoneText(entry.name, std::strlen(entry.name));
			Dx12NoteMemoryEvent("free", entry.site, entry.bytes, entry.name);
			if (entry.object) static_cast<IUnknown*>(entry.object)->Release();
			entry.object = nullptr;
			entry.token.reset();
			NoteFreedMemory(entry.bytes);
		}
		/** @brief Frees a resource. A committed one owns its memory, so its release is zoned like a heap's, or queued. */
		static void Dx12FreeResource(Dx12Device* impl, ResourceHandle h, const char* site) noexcept
		{
			Dx12Resource* resource = impl->resources.get(h);
			Dx12TapFreed(impl, h, resource);
			if (!resource || !resource->live) {
				impl->resources.free(h);
				return;
			}
			if (impl->deferredFrees.On() && resource->res) {
				ID3D12Resource* object = resource->res.Get();
				if (Dx12DeferRelease(impl, object, resource->live, resource->committedBytes, Dx12CommittedGroup(object), site,
						resource->committedName.c_str())) {
					// The queue holds the reference now.
					(void)resource->res.Detach();
					impl->resources.free(h);
					return;
				}
			}
			impl->deferredFrees.NoteInline();
			ZoneScopedN("RHI.DX12.ReleaseCommitted");
			ZoneValue(resource->committedBytes);
			const uint64_t bytes = resource->committedBytes;
			Dx12NoteMemoryEvent("free", site, bytes, resource->committedName.c_str());
			impl->resources.free(h);
			NoteFreedMemory(bytes);
		}
		static Format DxFormatOf(DXGI_FORMAT a_format) noexcept {
			for (uint32_t i = 1; i <= static_cast<uint32_t>(kLastFormat); ++i)
				if (ToDxgi(static_cast<Format>(i)) == a_format) return static_cast<Format>(i);
			return Format::Unknown;
		}
		static void DxNoteSwapchainImage(ResourceHandle a_handle, DXGI_FORMAT a_format, uint32_t a_width, uint32_t a_height) noexcept {
			notes::NoteImported(a_handle, ResourceType::Texture2D, DxFormatOf(a_format), a_width, a_height, 1, 1, 0, "Swapchain image");
		}
		static void d_destroyBuffer(DeviceDeletionContext* d, ResourceHandle h) noexcept
		{
			notes::NoteGone(h);
			Dx12KeptNoteFreed(dx12_detail::Dev(d), h);
			Dx12ReleaseViewRef(dx12_detail::Dev(d), h);
			Dx12FreeResource(dx12_detail::Dev(d), h, "Buffer");
		}
		static void d_destroyTexture(DeviceDeletionContext* d, ResourceHandle h) noexcept
		{
			notes::NoteGone(h);
			Dx12KeptNoteFreed(dx12_detail::Dev(d), h);
			Dx12FreeResource(dx12_detail::Dev(d), h, "Texture");
		}
		static void d_destroySampler(DeviceDeletionContext* d, SamplerHandle h) noexcept
		{
			dx12_detail::Dev(d)->samplers.free(h);
		}
		static void d_destroyPipeline(DeviceDeletionContext* d, PipelineHandle h) noexcept
		{
			if (auto* impl = dx12_detail::Dev(d); impl->capture.enabled.load(std::memory_order_relaxed)) {
				std::lock_guard lock(impl->capture.mutex);
				impl->capture.pipelines.erase((uint64_t(h.generation) << 32) | h.index);
			}
			dx12_detail::Dev(d)->pipelines.free(h);
		}

		// TOOD: Abstract out a bunch of this for use with DXR pipelines as well
		static Result d_createWorkGraph(Device* d, const WorkGraphDesc& desc, WorkGraphPtr& out) noexcept
		{
			if (!d) return Result::InvalidArgument;
			auto* dimpl = static_cast<Dx12Device*>(d->impl);
			if (!dimpl || !dimpl->pNativeDevice) return Result::InvalidArgument;
			if (!desc.programName || desc.programName[0] == '\0') return Result::InvalidArgument;
			if (desc.libraries.size == 0) return Result::InvalidArgument;

			if (desc.flags & WorkGraphFlags::WorkGraphFlagsEntrypointGraphicsNodesRasterizeInOrder) {
				// Not yet supported in d3d12.h
				spdlog::error("DX12 work graph creation: EntrypointGraphicsNodesRasterizeInOrder flag is not supported yet");
				return Result::InvalidArgument;
			}

			// Feature gate, should have already checked through RHI, but just in case
			{
				D3D12_FEATURE_DATA_D3D12_OPTIONS21 opt{};
				const HRESULT featureHr = dimpl->pNativeDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS21, &opt, sizeof(opt));
				if (FAILED(featureHr)) {
					spdlog::error(
						"DX12 work graph creation: CheckFeatureSupport(OPTIONS21) failed hr=0x{:08X}",
						static_cast<unsigned>(featureHr));
					return Result::Unsupported;
				}
				if (opt.WorkGraphsTier == D3D12_WORK_GRAPHS_TIER_NOT_SUPPORTED) {
					spdlog::error("DX12 work graph creation: WorkGraphsTier reports NOT_SUPPORTED for program '{}'", desc.programName);
					return Result::Unsupported;
				}
			}

			struct StringStore {
				std::deque<std::wstring> ws;
				LPCWSTR W(const char* s) {
					ws.emplace_back(s2ws(std::string(s ? s : "")));
					return ws.back().c_str();
				}
			};

			StringStore strings;

			CD3DX12_STATE_OBJECT_DESC soDesc(D3D12_STATE_OBJECT_TYPE_EXECUTABLE);

			if (desc.allowStateObjectAdditions) {
				auto* cfg = soDesc.CreateSubobject<CD3DX12_STATE_OBJECT_CONFIG_SUBOBJECT>();
				cfg->SetFlags(D3D12_STATE_OBJECT_FLAG_ALLOW_STATE_OBJECT_ADDITIONS);
			}

			// DXIL libraries
			for (const ShaderLibraryDesc& lib : desc.libraries) {
				auto* libSub = soDesc.CreateSubobject<CD3DX12_DXIL_LIBRARY_SUBOBJECT>();
				D3D12_SHADER_BYTECODE bc{ lib.dxil.data, lib.dxil.size };
				libSub->SetDXILLibrary(&bc);

				for (const ShaderExportDesc& ex : lib.exports) {
					if (!ex.name) continue;
					libSub->DefineExport(strings.W(ex.name), ex.exportToRename ? strings.W(ex.exportToRename) : nullptr);
				}
			}

			// Global root signature
			if (desc.globalRootSignature.valid()) {
				const auto* pl = dimpl->pipelineLayouts.get(desc.globalRootSignature);
				if (!pl || !pl->root) {
					spdlog::error("DX12 work graph creation: invalid global root signature handle for program '{}'", desc.programName);
					return Result::InvalidArgument;
				}
				auto* grs = soDesc.CreateSubobject<CD3DX12_GLOBAL_ROOT_SIGNATURE_SUBOBJECT>();
				grs->SetRootSignature(pl->root.Get());
			}

			// Local root signature associations
			for (const LocalRootAssociation& assoc : desc.localRootAssociations) {
				const auto* pl = dimpl->pipelineLayouts.get(assoc.localRootSignature);
				if (!pl || !pl->root) {
					spdlog::error("DX12 work graph creation: invalid local root signature handle for program '{}'", desc.programName);
					return Result::InvalidArgument;
				}

				auto* lrs = soDesc.CreateSubobject<CD3DX12_LOCAL_ROOT_SIGNATURE_SUBOBJECT>();
				lrs->SetRootSignature(pl->root.Get());

				auto* assocSub = soDesc.CreateSubobject<CD3DX12_SUBOBJECT_TO_EXPORTS_ASSOCIATION_SUBOBJECT>();
				assocSub->SetSubobjectToAssociate(*lrs);
				for (const char* s : assoc.exports) {
					if (!s) continue;
					assocSub->AddExport(strings.W(s));
				}
			}

			// Work graph
			auto* wg = soDesc.CreateSubobject<CD3DX12_WORK_GRAPH_SUBOBJECT>();
			LPCWSTR programNameW = strings.W(desc.programName);
			wg->SetProgramName(programNameW);
			if (desc.flags & WorkGraphFlags::WorkGraphFlagsIncludeAllAvailableNodes) {
				wg->IncludeAllAvailableNodes();
			}

			auto toNodeId = [&](const NodeIDDesc& id) {
				return D3D12_NODE_ID{ strings.W(id.name), id.arrayIndex };
				};

			auto applyOutputOverrides = [&](CD3DX12_NODE_OUTPUT_OVERRIDES& ooHelper, const Span<NodeOutputOverrideDesc>& overrides) {
				for (const NodeOutputOverrideDesc& oo : overrides) {
					ooHelper.NewOutputOverride();
					ooHelper.OutputIndex(oo.outputIndex);
					if (oo.newName.has_value()) {
						ooHelper.NewName(strings.W(oo.newName->name), oo.newName->arrayIndex);
					}
					if (oo.allowSparseNodes.has_value()) {
						ooHelper.AllowSparseNodes(*oo.allowSparseNodes ? TRUE : FALSE);
					}
					if (oo.maxRecords.has_value()) {
						ooHelper.MaxOutputRecords(*oo.maxRecords);
					}
					if (oo.maxRecordsSharedWithOutputIndex.has_value()) {
						ooHelper.MaxOutputRecordsSharedWith(*oo.maxRecordsSharedWithOutputIndex);
					}
				}
				};

			auto applyCommonOverrides = [&](auto* node, const CommonComputeNodeOverridesDesc& c) {
				if (c.localRootArgumentsTableIndex.has_value()) {
					node->LocalRootArgumentsTableIndex(static_cast<UINT>(*c.localRootArgumentsTableIndex));
				}
				if (c.isProgramEntry.has_value()) {
					node->ProgramEntry(*c.isProgramEntry ? TRUE : FALSE);
				}
				if (c.newName.has_value()) {
					node->NewName(toNodeId(*c.newName));
				}
				if (c.shareInputOf.has_value()) {
					node->ShareInputOf(toNodeId(*c.shareInputOf));
				}
				applyOutputOverrides(node->NodeOutputOverrides(), c.outputOverrides);
				};

			// Explicit nodes
			for (const NodeOverrideDesc& n : desc.explicitNodes) {
				if (!n.shaderExport || n.shaderExport[0] == '\0') continue;

				switch (n.overridesType) {
				case NodeOverridesType::BroadcastingLaunch: {
					auto* node = wg->CreateBroadcastingLaunchNodeOverrides(strings.W(n.shaderExport));
					applyCommonOverrides(node, n.broadcasting);
					if (n.broadcasting.dispatchGrid.has_value()) {
						const auto& g = *n.broadcasting.dispatchGrid;
						node->DispatchGrid(g.x, g.y, g.z);
					}
					if (n.broadcasting.maxDispatchGrid.has_value()) {
						const auto& g = *n.broadcasting.maxDispatchGrid;
						node->MaxDispatchGrid(g.x, g.y, g.z);
					}
				} break;

				case NodeOverridesType::CoalescingLaunch: {
					auto* node = wg->CreateCoalescingLaunchNodeOverrides(strings.W(n.shaderExport));
					applyCommonOverrides(node, n.coalescing);
				} break;

				case NodeOverridesType::ThreadLaunch: {
					auto* node = wg->CreateThreadLaunchNodeOverrides(strings.W(n.shaderExport));
					applyCommonOverrides(node, n.thread);
				} break;

				case NodeOverridesType::CommonCompute: {
					auto* node = wg->CreateCommonComputeNodeOverrides(strings.W(n.shaderExport));
					applyCommonOverrides(node, n.common);
				} break;

				case NodeOverridesType::None:
				default:
					wg->CreateShaderNode(strings.W(n.shaderExport));
					break;
				}
			}

			// Entry points
			for (const NodeIDDesc& e : desc.entrypoints) {
				wg->AddEntrypoint(toNodeId(e));
			}

			ComPtr<ID3D12StateObject> stateObject;
			if (const auto hr = dimpl->pNativeDevice->CreateStateObject(soDesc, IID_PPV_ARGS(&stateObject)); FAILED(hr)) {
				spdlog::error(
					"DX12 work graph creation: CreateStateObject failed for program '{}' hr=0x{:08X}",
					desc.programName,
					static_cast<unsigned>(hr));
				RHI_FAIL(ToRHI(hr));
			}

			ComPtr<ID3D12StateObjectProperties1> props1;
			if (const auto hr = stateObject.As(&props1); FAILED(hr) || !props1) {
				spdlog::error(
					"DX12 work graph creation: QueryInterface(ID3D12StateObjectProperties1) failed for program '{}' hr=0x{:08X} props1={}",
					desc.programName,
					static_cast<unsigned>(hr),
					static_cast<bool>(props1));
				RHI_FAIL(Result::Failed);
			}
			ComPtr<ID3D12WorkGraphProperties> wgProps;
			if (const auto hr = stateObject.As(&wgProps); FAILED(hr) || !wgProps) {
				spdlog::error(
					"DX12 work graph creation: QueryInterface(ID3D12WorkGraphProperties) failed for program '{}' hr=0x{:08X} wgProps={}",
					desc.programName,
					static_cast<unsigned>(hr),
					static_cast<bool>(wgProps));
				RHI_FAIL(Result::Failed);
			}

			const D3D12_PROGRAM_IDENTIFIER programId = props1->GetProgramIdentifier(programNameW);
			const UINT wgIndex = wgProps->GetWorkGraphIndex(programNameW);
			const UINT numEntries = wgProps->GetNumEntrypoints(wgIndex);
			if (numEntries == 0) {
				spdlog::error("DX12 work graph creation: no entrypoints found for program '{}'", desc.programName);
				RHI_FAIL(Result::InvalidArgument);
			}
			D3D12_WORK_GRAPH_MEMORY_REQUIREMENTS mem{};
			wgProps->GetWorkGraphMemoryRequirements(wgIndex, &mem);

			auto handle = dimpl->workGraphs.alloc(Dx12WorkGraph(stateObject, props1, wgProps, programId, wgIndex, mem, dimpl));
			WorkGraph ret(handle);
			ret.vt = &g_wgvt;
			ret.impl = dimpl;
			out = MakeWorkGraphPtr(d, ret, dimpl->selfWeak.lock());
			return Result::Ok;
		}

		static void d_destroyWorkGraph(DeviceDeletionContext* d, WorkGraphHandle h) noexcept
		{
			dx12_detail::Dev(d)->workGraphs.free(h);
		}

		static void d_destroyCommandList(DeviceDeletionContext* d, CommandList* p) noexcept {
			if (!d || !p || !p->IsValid()) {
				BreakIfDebugging();
				return;
			}
			auto* impl = dx12_detail::Dev(d);
			uint64_t pageBytes = 0;
			if (auto* state = impl->commandLists.get(p->GetHandle())) {
				Dx12ReleaseCrashMarkerSlot(*state);
				for (const auto& page : state->rootCbvScratchPages) pageBytes += page.capacity;
			}
			if (!pageBytes) {
				impl->commandLists.free(p->GetHandle());
				return;
			}
			// The list's root CBV scratch pages are committed resources: their release frees memory.
			if (impl->deferredFrees.On()) {
				if (auto* state = impl->commandLists.get(p->GetHandle())) {
					for (auto& page : state->rootCbvScratchPages) {
						ID3D12Resource* object = page.resource.Get();
						if (Dx12DeferRelease(impl, object, page.live, page.capacity, Dx12CommittedGroup(object), "RootConstants", "root CBV scratch"))
							(void)page.resource.Detach();
					}
				}
				impl->commandLists.free(p->GetHandle());
				p->Reset();
				return;
			}
			ZoneScopedN("RHI.DX12.ReleaseCommitted");
			ZoneValue(pageBytes);
			Dx12NoteMemoryEvent("free", "RootConstants", pageBytes, "root CBV scratch");
			impl->commandLists.free(p->GetHandle());
			p->Reset();
		}

		static Queue d_getQueue(Device* d, QueueKind qk) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			QueueHandle h = (qk == QueueKind::Graphics ? impl->gfxHandle : qk == QueueKind::Compute ? impl->compHandle : impl->copyHandle);
			Queue out{ qk, h }; out.vt = &g_qvt;
			out.impl = impl;
			return out;
		}

		static Result d_createQueue(Device* d, QueueKind qk, const char* name, Queue& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);

			D3D12_COMMAND_LIST_TYPE type{};
			switch (qk) {
			case QueueKind::Graphics: type = D3D12_COMMAND_LIST_TYPE_DIRECT;  break;
			case QueueKind::Compute:  type = D3D12_COMMAND_LIST_TYPE_COMPUTE; break;
			case QueueKind::Copy:     type = D3D12_COMMAND_LIST_TYPE_COPY;    break;
			default: RHI_FAIL(Result::InvalidArgument);
			}

			Dx12QueueState qs{};
			D3D12_COMMAND_QUEUE_DESC qd{};
			qd.Type = type;

			ComPtr<ID3D12CommandQueue> qProxy;
			HRESULT hr = impl->pSLProxyDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&qProxy));
			if (FAILED(hr)) { RHI_FAIL(ToRHI(hr)); }
			qs.pSLProxyQueue = qProxy;

			// Streamline: extract native queue
			if (impl->steamlineInitialized)
			{
			#if BASICRHI_ENABLE_STREAMLINE
				ID3D12CommandQueue* qNative = nullptr;
				if (SL_FAILED(res, g_dx12Streamline.getNativeInterface(qs.pSLProxyQueue.Get(), (void**)&qNative)))
					qs.pNativeQueue = qs.pSLProxyQueue;
				else
					qs.pNativeQueue.Attach(qNative);
			#else
				qs.pNativeQueue = qs.pSLProxyQueue;
			#endif
			}
			else
			{
				qs.pNativeQueue = qs.pSLProxyQueue;
			}

			qs.dev = impl;
			hr = impl->pNativeDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&qs.fence));
			if (FAILED(hr)) { RHI_FAIL(ToRHI(hr)); }

			if (name) {
				const int wLen = MultiByteToWideChar(CP_UTF8, 0, name, -1, nullptr, 0);
				if (wLen > 0) {
					std::vector<wchar_t> wname(wLen);
					MultiByteToWideChar(CP_UTF8, 0, name, -1, wname.data(), wLen);
					if (qs.pNativeQueue)  qs.pNativeQueue->SetName(wname.data());
					if (qs.pSLProxyQueue && qs.pSLProxyQueue.Get() != qs.pNativeQueue.Get())
						qs.pSLProxyQueue->SetName(wname.data());
				}
			}

			QueueHandle h = impl->queues.alloc(qs);
			out = Queue{ qk, h };
			out.vt = &g_qvt;
			out.impl = impl;
			return Result::Ok;
		}

		static void d_destroyQueue(DeviceDeletionContext* ctx, QueueHandle h) noexcept {
			auto* impl = dx12_detail::Dev(ctx);
			if (!impl) return;
			auto* qs = impl->queues.get(h);
			if (!qs) return;
			// Drain the queue before destroying it
			Dx12WaitQueueIdle(*qs);
			Dx12DestroyTracyGpuContext(*qs);
			if (qs->hasProgress) impl->timelines.free(qs->progress);
			impl->queues.free(h);
		}

		static void Dx12WaitDeviceIdle(Dx12Device* impl) noexcept {
			// Copies, which keep the queues alive: other threads may make and destroy queues during the wait, which holds no lock.
			std::vector<Dx12QueueState> queues;
			{
				const std::shared_lock lock(impl->queues.mutex);
				for (const auto& slot : impl->queues.slots) {
					if (slot.alive) queues.push_back(slot.obj);
				}
			}
			for (auto& queue : queues) Dx12WaitQueueIdle(queue);
		}

		static Result d_waitIdle(Device* d) noexcept {
			Dx12WaitDeviceIdle(static_cast<Dx12Device*>(d->impl));
			return Result::Ok;
		}
		static void   d_flushDeletionQueue(Device*) noexcept {}

		// Swapchain create/destroy
		static bool sc_isColorSpaceSupported(Swapchain* sc, SwapchainColorSpace colorSpace) noexcept;
		static DXGI_COLOR_SPACE_TYPE Dx12ColorSpace(SwapchainColorSpace colorSpace) noexcept;

		// References to the native swap chain still held elsewhere after BasicRHI let go of the last one it destroyed. -1: none was destroyed.
		// While one is held, DXGI refuses the window another flip-model swap chain.
		static std::atomic<long> g_dx12LastSwapchainReferences{ -1 };
		static std::string Dx12WindowClass(HWND hwnd) {
			char name[128]{};
			return GetClassNameA(hwnd, name, sizeof(name)) > 0 ? std::string(name) : std::string();
		}

		// DXGI would take the swap chain into exclusive full screen on Alt+Enter, and a swap chain must be windowed when it is released.
		// The window's owner decides about its size and mode. The setting belongs to the factory that made the swap chain, so one made on
		// another factory for the same window does not count. The parent of the native swap chain is that factory under any proxy.
		static void Dx12LeaveWindowAlone(IDXGISwapChain3* swapchain, HWND hwnd) noexcept {
			ComPtr<IDXGIFactory> factory;
			HRESULT hr = swapchain->GetParent(IID_PPV_ARGS(&factory));
			if (SUCCEEDED(hr)) {
				hr = factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
			}
			if (FAILED(hr)) {
				spdlog::warn("BasicRHI DX12: DXGI keeps its Alt+Enter handling for window {} ({:#010x})", static_cast<void*>(hwnd), static_cast<uint32_t>(hr));
			}
		}

		static Result d_createSwapchainFromDesc(Device* d, const SwapchainDesc& scDesc, SwapchainPtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			void* const hwnd = scDesc.hwnd;
			const uint32_t w = scDesc.width;
			const uint32_t h = scDesc.height;
			const Format fmt = scDesc.format;
			const uint32_t bufferCount = scDesc.bufferCount;
			const bool allowTearing = scDesc.allowTearing;
			const Format createFormat = scDesc.colorSpace == SwapchainColorSpace::Hdr10St2084 ? Format::R10G10B10A2_UNorm
				: scDesc.colorSpace == SwapchainColorSpace::ScRgbLinear ? Format::R16G16B16A16_Float
				: fmt;
			DXGI_SWAP_CHAIN_DESC1 desc{};
			desc.BufferCount = bufferCount;
			desc.Width = w;
			desc.Height = h;
			desc.Format = ToDxgi(createFormat);
			desc.SampleDesc = { 1,0 };
			desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
			desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
			auto flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT | DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
			if (allowTearing) {
				flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
			}
			desc.Flags = flags;

			ComPtr<IDXGISwapChain1> sc1;
			auto* gfxState = impl->queues.get(impl->gfxHandle);
			if (const auto hr = impl->pSLProxyFactory->CreateSwapChainForHwnd(gfxState->pSLProxyQueue.Get(), static_cast<HWND>(hwnd), &desc, nullptr, nullptr, &sc1); FAILED(hr)) {
				// Access denied means that the window still has a flip-model swap chain, of ours or of another module.
				spdlog::error("BasicRHI DX12: CreateSwapChainForHwnd failed with {:#010x} for window {} ({}, class '{}'): {}x{}, {} buffers, format {}, flags {:#x}, presentation layer {}; "
							  "references left by the last swap chain released: {}",
					static_cast<uint32_t>(hr), hwnd, IsWindow(static_cast<HWND>(hwnd)) ? "valid" : "not a window", Dx12WindowClass(static_cast<HWND>(hwnd)), w, h, bufferCount,
					static_cast<int>(desc.Format), desc.Flags, scDesc.presentationLayer, g_dx12LastSwapchainReferences.load(std::memory_order_relaxed));
				RHI_FAIL(ToRHI(hr));
			}
			ComPtr<IDXGISwapChain3> proxySc3;
			if (const auto hr = sc1.As(&proxySc3); FAILED(hr)) {
				RHI_FAIL(ToRHI(hr));
			}

			ComPtr<IDXGISwapChain3> nativeSc3;
		#if BASICRHI_ENABLE_STREAMLINE
			if (impl->steamlineInitialized) {
				IDXGISwapChain3* nativeSc3Raw = nullptr;
				g_dx12Streamline.getNativeInterface(proxySc3.Get(), reinterpret_cast<void**>(&nativeSc3Raw));
				nativeSc3.Attach(nativeSc3Raw);
			}
			else {
		#else
			{
		#endif
				nativeSc3 = proxySc3;
			}
			if (!nativeSc3) {
				RHI_FAIL(Result::InvalidNativePointer);
			}
			Dx12LeaveWindowAlone(nativeSc3.Get(), static_cast<HWND>(hwnd));

			std::vector<ComPtr<ID3D12Resource>> imgs(bufferCount);
			std::vector<ResourceHandle> imgHandles(bufferCount);

			// A presentation layer hands out its own images through the proxy.
			IDXGISwapChain3* const imageSource = scDesc.presentationLayer ? proxySc3.Get() : nativeSc3.Get();
			for (UINT i = 0; i < bufferCount; i++) {
				auto hr = imageSource->GetBuffer(i, IID_PPV_ARGS(&imgs[i]));
				if (FAILED(hr)) {
					RHI_FAIL(ToRHI(hr));
				}
				const std::wstring backbufferName = L"DX12 Swapchain Backbuffer " + std::to_wstring(i);
				imgs[i]->SetName(backbufferName.c_str());
				// Register as a TextureHandle
				Dx12Resource t(imgs[i], desc.Format, w, h, 1, 1, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, impl);
				imgHandles[i] = impl->resources.alloc(t);
				DxNoteSwapchainImage(imgHandles[i], desc.Format, w, h);
			}

			auto scWrap = Dx12Swapchain(
				nativeSc3, proxySc3, desc.Format, w, h, bufferCount,
				desc.Flags,
				imgs, imgHandles,
				impl
			);
			scWrap.sdrFormat = fmt;
			scWrap.presentationLayer = scDesc.presentationLayer;
			if (ComPtr<IDXGISwapChain2> sc2; SUCCEEDED(proxySc3.As(&sc2))) {
				scWrap.frameLatencyWaitable = sc2->GetFrameLatencyWaitableObject();
			}
			scWrap.current = proxySc3->GetCurrentBackBufferIndex();

			auto scHandle = impl->swapchains.alloc(scWrap);

			Swapchain ret{ scHandle };
			ret.impl = impl;
			ret.vt = &g_scvt;
			out = MakeSwapchainPtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			if (scDesc.colorSpace != SwapchainColorSpace::SrgbNonlinear) {
				Dx12Swapchain* const s = impl->swapchains.get(scHandle);
				if (!sc_isColorSpaceSupported(&out.Get(), scDesc.colorSpace)) {
					out.Reset();
					return Result::Unsupported;
				}
				if (const HRESULT hr = proxySc3->SetColorSpace1(Dx12ColorSpace(scDesc.colorSpace)); FAILED(hr)) {
					out.Reset();
					return ToRHI(hr);
				}
				s->colorSpace = scDesc.colorSpace;
			}
			return Result::Ok;
		}

		static Result d_createSwapchain(Device* d, void* hwnd, const uint32_t w, const uint32_t h, const Format fmt, const uint32_t bufferCount, const bool allowTearing, SwapchainPtr& out) noexcept {
			SwapchainDesc desc{};
			desc.hwnd = hwnd;
			desc.width = w;
			desc.height = h;
			desc.format = fmt;
			desc.bufferCount = bufferCount;
			desc.allowTearing = allowTearing;
			return d_createSwapchainFromDesc(d, desc, out);
		}

		/**
		 * @brief Drops the capture tables' references to a swapchain's images. The tables hold every viewed resource, and DXGI neither
		 * resizes nor destroys a swapchain while a reference to one of its images is left. Called before the swapchain lets go of them.
		 */
		static void Dx12ForgetCapturedImages(Dx12Device* impl, const Dx12Swapchain& a_swapchain) noexcept {
			auto& tables = impl->capture;
			if (!tables.enabled.load(std::memory_order_relaxed))
				return;
			std::lock_guard lock(tables.mutex);
			std::erase_if(tables.slots, [&](const auto& entry) {
				const ID3D12Resource* const resource = entry.second.resource.Get();
				return resource && std::ranges::any_of(a_swapchain.images, [&](const auto& image) { return image.Get() == resource; });
			});
		}

		static void d_destroySwapchain(DeviceDeletionContext*, Swapchain* sc) noexcept {
			auto* s = dx12_detail::SC(sc);
			if (!s) { sc->impl = nullptr; sc->vt = nullptr; return; }
			if (s->frameLatencyWaitable) {
				CloseHandle(s->frameLatencyWaitable);
				s->frameLatencyWaitable = nullptr;
			}

			// Ensure GPU is idle before ripping out backbuffers.
			if (s->dev) {
				Dx12WaitDeviceIdle(s->dev);
			}

			if (s->dev)
			{
				Dx12ForgetCapturedImages(s->dev, *s);
				// Release references held by the resource registry and free the handles.
				for (auto h : s->imageHandles)
				{
					if (h.generation != 0) // invalid guard
					{
						if (auto* r = s->dev->resources.get(h))
							r->res.Reset(); // drop ID3D12Resource ref so DXGI can actually destroy
						s->dev->resources.free(h);
					}
				}
				// The buffers first, then the proxy, which holds the native swap chain too.
				s->images.clear();
				const bool layered = s->presentationLayer;
				const bool ownNative = s->pNativeSC.Get() != s->pSlProxySC.Get();
				IDXGISwapChain3* const native = s->pNativeSC.Detach();
				IDXGISwapChain3* const proxy = s->pSlProxySC.Detach();
				const long proxyLeft = proxy ? static_cast<long>(proxy->Release()) : 0;
				const long nativeLeft = native ? static_cast<long>(native->Release()) : 0;
				g_dx12LastSwapchainReferences.store(nativeLeft, std::memory_order_relaxed);
				spdlog::info("BasicRHI DX12: swap chain released (presentation layer {}); references left: proxy {}, native {}{}", layered, proxyLeft, nativeLeft,
					ownNative ? "" : " (one object)");
				s->dev->swapchains.free(sc->GetHandle());
			}

			sc->impl = nullptr;
			sc->vt = nullptr;
		}

		static void d_destroyDevice(Device* d) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			impl->Shutdown();
			d->vt = nullptr;
		}

		static D3D12_SHADER_VISIBILITY ToDx12Vis(ShaderStage s) {
			switch (s) {
			case ShaderStage::Vertex: return D3D12_SHADER_VISIBILITY_VERTEX;
			case ShaderStage::Pixel:  return D3D12_SHADER_VISIBILITY_PIXEL;
			case ShaderStage::Mesh:  return D3D12_SHADER_VISIBILITY_MESH;
			case ShaderStage::Task:  return D3D12_SHADER_VISIBILITY_AMPLIFICATION;
			case ShaderStage::Compute: return D3D12_SHADER_VISIBILITY_ALL;
			default:                  return D3D12_SHADER_VISIBILITY_ALL;
			}
		}

		static bool Dx12UsesEmulatedRootConstants(const PushConstantRangeDesc& pc) noexcept {
			return pc.type == PushConstantRangeType::EmulatedRootConstants;
		}

		static size_t Dx12AlignUpSize(size_t value, size_t alignment) noexcept {
			return (value + (alignment - 1)) & ~(alignment - 1);
		}

		static bool Dx12EnsureRootCbvScratchPage(Dx12Device* impl, Dx12CommandList& list, size_t minSize) noexcept {
			constexpr size_t kDefaultPageSize = 64 * 1024;
			const size_t capacity = (std::max)(Dx12AlignUpSize(minSize, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT), kDefaultPageSize);

			D3D12_HEAP_PROPERTIES hp{};
			hp.Type = D3D12_HEAP_TYPE_UPLOAD;
			hp.CreationNodeMask = 1;
			hp.VisibleNodeMask = 1;

			const D3D12_RESOURCE_DESC1 desc = MakeBufferDesc1(capacity, D3D12_RESOURCE_FLAG_NONE);

			ZoneScopedN("RHI.DX12.CreateCommitted");
			ZoneValue(capacity);
			Dx12NoteMemoryEvent("alloc", "RootConstants", capacity, "root CBV scratch");
			Microsoft::WRL::ComPtr<ID3D12Resource> resource;
			const HRESULT hr = Dx12AllocateWithRetry(impl, [&] { return impl->pNativeDevice->CreateCommittedResource3(
				&hp,
				D3D12_HEAP_FLAG_NONE,
				&desc,
				D3D12_BARRIER_LAYOUT_UNDEFINED,
				nullptr,
				nullptr,
				0,
				nullptr,
				IID_PPV_ARGS(&resource)); });
			if (FAILED(hr) || !resource) {
				spdlog::error(
					"DX12 root CBV scratch allocation failed: hr=0x{:08X}, capacity={}",
					static_cast<uint32_t>(hr),
					capacity);
				return false;
			}

			void* mapped = nullptr;
			if (FAILED(resource->Map(0, nullptr, &mapped)) || !mapped) {
				spdlog::error("DX12 root CBV scratch map failed for capacity={}", capacity);
				return false;
			}

			Dx12CommandList::RootCbvScratchPage page{};
			page.gpuBase = resource->GetGPUVirtualAddress();
			page.capacity = capacity;
			page.cursor = 0;
			page.mapped = static_cast<uint8_t*>(mapped);
			page.resource = std::move(resource);
			page.live = Dx12TrackLive(static_cast<uint32_t>(LiveMemorySite::RootConstants), Dx12LiveKind(hp), capacity);
			list.rootCbvScratchPages.push_back(std::move(page));
			return true;
		}

		static bool Dx12AllocateRootCbvScratch(Dx12CommandList* list, size_t size, D3D12_GPU_VIRTUAL_ADDRESS& gpuAddress, void*& cpuAddress) noexcept {
			if (!list || !list->dev || size == 0) {
				return false;
			}

			for (auto& page : list->rootCbvScratchPages) {
				const size_t alignedCursor = Dx12AlignUpSize(page.cursor, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
				if (alignedCursor + size > page.capacity) {
					continue;
				}

				gpuAddress = page.gpuBase + alignedCursor;
				cpuAddress = page.mapped + alignedCursor;
				page.cursor = alignedCursor + size;
				return true;
			}

			if (!Dx12EnsureRootCbvScratchPage(list->dev, *list, size)) {
				return false;
			}

			auto& page = list->rootCbvScratchPages.back();
			gpuAddress = page.gpuBase;
			cpuAddress = page.mapped;
			page.cursor = size;
			return true;
		}

		static Dx12CommandList::RootCbvShadowState* Dx12GetRootCbvShadowState(
			Dx12CommandList* list,
			const Dx12PipelineLayout::RootConstParam& rc) noexcept {
			for (size_t index = 0; index < list->activeRootCbvShadowStateCount; ++index) {
				auto& state = list->rootCbvShadowStates[index];
				if (state.set == rc.set && state.binding == rc.binding && state.rootIndex == rc.rootIndex) {
					if (state.values.size() != rc.num32) {
						state.values.assign(rc.num32, 0u);
					}
					return &state;
				}
			}

			if (list->activeRootCbvShadowStateCount == list->rootCbvShadowStates.size()) {
				list->rootCbvShadowStates.emplace_back();
			}
			auto& state = list->rootCbvShadowStates[list->activeRootCbvShadowStateCount++];
			state.set = rc.set;
			state.binding = rc.binding;
			state.rootIndex = rc.rootIndex;
			state.values.assign(rc.num32, 0u);
			return &state;
		}

		static Result d_createPipelineLayout(Device* d, const PipelineLayoutDesc& ld, PipelineLayoutPtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			uint32_t pushIndexCount = 0, pushAddressCount = 0;
			for (uint32_t i = 0; i < ld.ranges.size; ++i) {
				const LayoutBindingRange& range = ld.ranges.data[i];
				if (range.source == LayoutRangeSource::HeapSlot) {
					continue;
				}
				const bool pushAddress = range.source == LayoutRangeSource::PushAddress;
				if (range.source != LayoutRangeSource::PushIndex && !pushAddress) {
					RHI_FAIL(Result::Unsupported);  // VK_EXT_descriptor_heap mappings have no D3D12 equivalent
				}
				// The slot must be a dword of a RootConstants32 range, and an address two. A sampler table would need the other heap.
				const uint64_t lastDword = uint64_t(range.addressOffset32) + (pushAddress ? 2ull * range.count - 1ull : 0ull);
				const bool validSlot = range.addressRootIndex < ld.pushConstants.size &&
				                       !Dx12UsesEmulatedRootConstants(ld.pushConstants.data[range.addressRootIndex]) &&
				                       range.count != 0 && lastDword < ld.pushConstants.data[range.addressRootIndex].num32BitValues;
				if (pushAddress && (!validSlot || range.samplers || range.shaderResources)) {
					spdlog::error("DX12 CreatePipelineLayout: push address range at space {} register {} needs its addresses inside a RootConstants32 "
						"range and constant buffers only", range.set, range.binding);
					RHI_FAIL(Result::InvalidArgument);
				}
				if (pushAddress) {
					pushAddressCount += range.count;
					continue;
				}
				if (!validSlot || range.samplers || range.count == 0) {
					spdlog::error("DX12 CreatePipelineLayout: push index range at space {} register {} needs a slot inside a RootConstants32 range "
						"and no samplers", range.set, range.binding);
					RHI_FAIL(Result::InvalidArgument);
				}
				++pushIndexCount;
			}

			// Root parameters: the push constants in declaration order (root index = range index), then one descriptor table per
			// PushIndex range, then one constant buffer view per buffer of the PushAddress ranges. Tables and views go after the
			// constants: other parameters before the root constants slow Pascal down.
			std::vector<D3D12_ROOT_PARAMETER1> params;
			params.reserve(ld.pushConstants.size + pushIndexCount + pushAddressCount);
			std::vector<D3D12_ROOT_PARAMETER> paramsV10;
			paramsV10.reserve(ld.pushConstants.size + pushIndexCount + pushAddressCount);
			// The tables' ranges, reserved up front so the parameters' pointers stay valid.
			std::vector<D3D12_DESCRIPTOR_RANGE1> tableRanges;
			tableRanges.reserve(pushIndexCount);
			std::vector<D3D12_DESCRIPTOR_RANGE> tableRangesV10;
			tableRangesV10.reserve(pushIndexCount);
			uint32_t rootDwords = 0;
			for (uint32_t i = 0; i < ld.pushConstants.size; ++i) {
				const auto& pc = ld.pushConstants.data[i];
				const bool useRootCbv = Dx12UsesEmulatedRootConstants(pc);
				D3D12_ROOT_PARAMETER1 p{};
				p.ParameterType = useRootCbv ? D3D12_ROOT_PARAMETER_TYPE_CBV : D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
				if (useRootCbv) {
					p.Descriptor.ShaderRegister = pc.binding;
					p.Descriptor.RegisterSpace = pc.set;
					p.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_NONE;
				}
				else {
					p.Constants.Num32BitValues = pc.num32BitValues;
					p.Constants.ShaderRegister = pc.binding;   // binding -> ShaderRegister
					p.Constants.RegisterSpace = pc.set;       // set     -> RegisterSpace
				}
				p.ShaderVisibility = ToDx12Vis(pc.visibility);
				params.push_back(p);

				D3D12_ROOT_PARAMETER pV10{};
				pV10.ParameterType = useRootCbv ? D3D12_ROOT_PARAMETER_TYPE_CBV : D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
				if (useRootCbv) {
					pV10.Descriptor.ShaderRegister = pc.binding;
					pV10.Descriptor.RegisterSpace = pc.set;
				}
				else {
					pV10.Constants.Num32BitValues = pc.num32BitValues;
					pV10.Constants.ShaderRegister = pc.binding;
					pV10.Constants.RegisterSpace = pc.set;
				}
				pV10.ShaderVisibility = ToDx12Vis(pc.visibility);
				paramsV10.push_back(pV10);
				rootDwords += useRootCbv ? 2u : pc.num32BitValues;
			}

			std::vector<Dx12PipelineLayout::PushIndexTable> pushIndexTables;
			pushIndexTables.reserve(pushIndexCount);
			for (uint32_t i = 0; i < ld.ranges.size; ++i) {
				const LayoutBindingRange& range = ld.ranges.data[i];
				if (range.source != LayoutRangeSource::PushIndex) {
					continue;
				}
				D3D12_DESCRIPTOR_RANGE1& r = tableRanges.emplace_back();
				const D3D12_DESCRIPTOR_RANGE_TYPE rangeType = range.shaderResources ? D3D12_DESCRIPTOR_RANGE_TYPE_SRV : D3D12_DESCRIPTOR_RANGE_TYPE_CBV;
				r.RangeType = rangeType;
				r.NumDescriptors = range.count;
				r.BaseShaderRegister = range.binding;
				r.RegisterSpace = range.set;
				// The pass's blocks do not change while the list executes, so the driver may read them early. A table of shader resource
				// views is written again between two submissions of a kept list, and barriers in the list may change what it views.
				r.Flags = range.shaderResources ? D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE | D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE :
				                                  D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
				r.OffsetInDescriptorsFromTableStart = 0;
				D3D12_DESCRIPTOR_RANGE& rV10 = tableRangesV10.emplace_back();
				rV10.RangeType = rangeType;
				rV10.NumDescriptors = range.count;
				rV10.BaseShaderRegister = range.binding;
				rV10.RegisterSpace = range.set;
				rV10.OffsetInDescriptorsFromTableStart = 0;

				Dx12PipelineLayout::PushIndexTable table{};
				table.rootIndex = static_cast<uint32_t>(params.size());
				table.pushRootIndex = range.addressRootIndex;
				table.dword = range.addressOffset32;
				table.slotOffset = range.recordOffset;
				table.count = range.count;
				table.shaderResources = range.shaderResources;
				pushIndexTables.push_back(table);

				D3D12_ROOT_PARAMETER1 p{};
				p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
				p.DescriptorTable.NumDescriptorRanges = 1;
				p.DescriptorTable.pDescriptorRanges = &r;
				p.ShaderVisibility = ToDx12Vis(range.visibility);
				params.push_back(p);
				D3D12_ROOT_PARAMETER pV10{};
				pV10.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
				pV10.DescriptorTable.NumDescriptorRanges = 1;
				pV10.DescriptorTable.pDescriptorRanges = &rV10;
				pV10.ShaderVisibility = ToDx12Vis(range.visibility);
				paramsV10.push_back(pV10);
				rootDwords += 1;
			}
			std::vector<Dx12PipelineLayout::PushAddressBuffer> pushAddressBuffers;
			pushAddressBuffers.reserve(pushAddressCount);
			for (uint32_t i = 0; i < ld.ranges.size; ++i) {
				const LayoutBindingRange& range = ld.ranges.data[i];
				if (range.source != LayoutRangeSource::PushAddress) {
					continue;
				}
				for (uint32_t b = 0; b < range.count; ++b) {
					pushAddressBuffers.push_back({ range.set, range.binding + b, static_cast<uint32_t>(params.size()), range.addressRootIndex, range.addressOffset32 + 2 * b });
					D3D12_ROOT_PARAMETER1 p{};
					p.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
					p.Descriptor.ShaderRegister = range.binding + b;
					p.Descriptor.RegisterSpace = range.set;
					p.Descriptor.Flags = D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE;
					p.ShaderVisibility = ToDx12Vis(range.visibility);
					params.push_back(p);
					D3D12_ROOT_PARAMETER pV10{};
					pV10.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
					pV10.Descriptor.ShaderRegister = range.binding + b;
					pV10.Descriptor.RegisterSpace = range.set;
					pV10.ShaderVisibility = ToDx12Vis(range.visibility);
					paramsV10.push_back(pV10);
					rootDwords += 2;
				}
			}
			if (rootDwords > 48) {
				spdlog::info("DX12 CreatePipelineLayout: root signature uses {} of 64 DWORDs ({} root constant ranges, {} push index tables, {} push address buffers)",
					rootDwords, static_cast<uint32_t>(ld.pushConstants.size), pushIndexCount, pushAddressCount);
			}

			// Static samplers
			std::vector<D3D12_STATIC_SAMPLER_DESC> ssmps;
			for (uint32_t i = 0; i < ld.staticSamplers.size; ++i) {
				const auto& ss = ld.staticSamplers.data[i];
				D3D12_STATIC_SAMPLER_DESC s{};
				s.Filter = BuildDxFilter(ss.sampler);
				s.AddressU = ToDX(ss.sampler.addressU);
				s.AddressV = ToDX(ss.sampler.addressV);
				s.AddressW = ToDX(ss.sampler.addressW);
				s.MipLODBias = ss.sampler.mipLodBias;
				s.MaxAnisotropy = ss.sampler.maxAnisotropy;
				s.ComparisonFunc = ss.sampler.compareEnable ? ToDX(ss.sampler.compareOp) : D3D12_COMPARISON_FUNC_NEVER;
				s.MinLOD = EffectiveDxMinLod(ss.sampler);
				s.MaxLOD = EffectiveDxMaxLod(ss.sampler);
				s.RegisterSpace = ss.set;     // set -> RegisterSpace
				s.ShaderVisibility = ToDx12Vis(ss.visibility);
				if (!DxStaticBorderColor(ss.sampler, s.BorderColor)) {
					spdlog::error("DX12 CreatePipelineLayout: the static sampler at space {} register {} has the border colour ({}, {}, {}, {}); a static sampler takes "
						"transparent black, opaque black or opaque white", ss.set, ss.binding, ss.sampler.borderColor[0], ss.sampler.borderColor[1],
						ss.sampler.borderColor[2], ss.sampler.borderColor[3]);
					RHI_FAIL(Result::Unsupported);
				}
				s.MaxAnisotropy = (ss.sampler.maxAnisotropy > 1) ? (std::min<uint32_t>(ss.sampler.maxAnisotropy, 16u)) : 1u;
				for (uint32_t element = 0; element < (std::max)(1u, ss.arrayCount); ++element) {
					s.ShaderRegister = ss.binding + element;
					ssmps.push_back(s);
				}
			}

			// Root signature flags
			D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
			rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
			rs.Desc_1_1.NumParameters = static_cast<UINT>(params.size());
			rs.Desc_1_1.pParameters = params.data();
			rs.Desc_1_1.NumStaticSamplers = static_cast<UINT>(ssmps.size());
			rs.Desc_1_1.pStaticSamplers = ssmps.data();
			rs.Desc_1_1.Flags =
				D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
				D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;

			if (ld.flags & PipelineLayoutFlags::PF_AllowInputAssembler) {
				rs.Desc_1_1.Flags |= D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
			}


			Microsoft::WRL::ComPtr<ID3DBlob> blob, err;
			HRESULT hr = D3DX12SerializeVersionedRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1_1, &blob, &err);
			if (FAILED(hr)) {
				const char* errorText = (err && err->GetBufferPointer())
					? static_cast<const char*>(err->GetBufferPointer())
					: "<no serializer error>";
				spdlog::error(
					"DX12 CreatePipelineLayout serialize failed: hr=0x{:08X}, flags=0x{:X}, pushConstantCount={}, staticSamplerCount={}, error={} ",
					static_cast<uint32_t>(hr),
					static_cast<uint32_t>(rs.Desc_1_1.Flags),
					static_cast<uint32_t>(ld.pushConstants.size),
					static_cast<uint32_t>(ld.staticSamplers.size),
					errorText);
				RHI_FAIL(ToRHI(hr));
			}

			UINT64 infoQueueStart = 0;
			Microsoft::WRL::ComPtr<ID3D12InfoQueue> infoQueue;
			if (SUCCEEDED(impl->pNativeDevice->QueryInterface(IID_PPV_ARGS(&infoQueue))) && infoQueue) {
				infoQueueStart = infoQueue->GetNumStoredMessagesAllowedByRetrievalFilter();
			}
			Microsoft::WRL::ComPtr<ID3D12RootSignature> root;
			hr = impl->pNativeDevice->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
				IID_PPV_ARGS(&root));
			if (FAILED(hr)) {
				auto probeRootSignature = [&](const char* label,
					const D3D12_ROOT_PARAMETER* probeParams,
					UINT probeParamCount,
					const D3D12_STATIC_SAMPLER_DESC* probeSamplers,
					UINT probeSamplerCount,
					D3D12_ROOT_SIGNATURE_FLAGS probeFlags) {
					D3D12_ROOT_SIGNATURE_DESC probeDesc{};
					probeDesc.NumParameters = probeParamCount;
					probeDesc.pParameters = probeParams;
					probeDesc.NumStaticSamplers = probeSamplerCount;
					probeDesc.pStaticSamplers = probeSamplers;
					probeDesc.Flags = probeFlags;

					Microsoft::WRL::ComPtr<ID3DBlob> probeBlob, probeErr;
					const HRESULT serializeHr = D3D12SerializeRootSignature(
						&probeDesc,
						D3D_ROOT_SIGNATURE_VERSION_1,
						&probeBlob,
						&probeErr);
					HRESULT createHr = E_FAIL;
					if (SUCCEEDED(serializeHr) && probeBlob) {
						Microsoft::WRL::ComPtr<ID3D12RootSignature> probeRoot;
						createHr = impl->pNativeDevice->CreateRootSignature(
							0,
							probeBlob->GetBufferPointer(),
							probeBlob->GetBufferSize(),
							IID_PPV_ARGS(&probeRoot));
					}

					const char* probeErrorText = (probeErr && probeErr->GetBufferPointer())
						? static_cast<const char*>(probeErr->GetBufferPointer())
						: "<no probe serializer error>";
					spdlog::error(
						"DX12 CreatePipelineLayout probe [{}]: serializeHr=0x{:08X}, createHr=0x{:08X}, paramCount={}, samplerCount={}, flags=0x{:X}, serializerError={}",
						label,
						static_cast<uint32_t>(serializeHr),
						static_cast<uint32_t>(createHr),
						probeParamCount,
						probeSamplerCount,
						static_cast<uint32_t>(probeFlags),
						probeErrorText);
				};

				probeRootSignature("empty", nullptr, 0, nullptr, 0, D3D12_ROOT_SIGNATURE_FLAG_NONE);
				probeRootSignature("samplers-only", nullptr, 0, ssmps.data(), static_cast<UINT>(ssmps.size()), D3D12_ROOT_SIGNATURE_FLAG_NONE);
				probeRootSignature("full-params-no-samplers", paramsV10.data(), static_cast<UINT>(paramsV10.size()), nullptr, 0, rs.Desc_1_1.Flags);
				probeRootSignature("reduced-params-with-samplers", paramsV10.data(), static_cast<UINT>((std::min<size_t>)(5, paramsV10.size())), ssmps.data(), static_cast<UINT>(ssmps.size()), D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);
				probeRootSignature("descriptor-params-only", paramsV10.size() >= 7 ? &paramsV10[5] : nullptr, paramsV10.size() >= 7 ? 2u : 0u, ssmps.data(), static_cast<UINT>(ssmps.size()), D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT);

				D3D12_FEATURE_DATA_ROOT_SIGNATURE rootSigFeature{};
				rootSigFeature.HighestVersion = D3D_ROOT_SIGNATURE_VERSION_1_1;
				HRESULT rootSigFeatureHr = impl->pNativeDevice->CheckFeatureSupport(
					D3D12_FEATURE_ROOT_SIGNATURE,
					&rootSigFeature,
					sizeof(rootSigFeature));

				D3D12_FEATURE_DATA_D3D12_OPTIONS options0{};
				HRESULT optionsHr = impl->pNativeDevice->CheckFeatureSupport(
					D3D12_FEATURE_D3D12_OPTIONS,
					&options0,
					sizeof(options0));

				D3D12_FEATURE_DATA_SHADER_MODEL shaderModelFeature{};
				shaderModelFeature.HighestShaderModel = D3D_HIGHEST_SHADER_MODEL;
				(void)impl->pNativeDevice->CheckFeatureSupport(
					D3D12_FEATURE_SHADER_MODEL,
					&shaderModelFeature,
					sizeof(shaderModelFeature));
				spdlog::error(
					"DX12 CreatePipelineLayout capabilities: highestShaderModel=0x{:X}, rootSignatureFeatureHr=0x{:08X}, highestRootSignatureVersion=0x{:X}, optionsHr=0x{:08X}, resourceBindingTier={}, resourceHeapTier={}",
					static_cast<uint32_t>(shaderModelFeature.HighestShaderModel),
					static_cast<uint32_t>(rootSigFeatureHr),
					static_cast<uint32_t>(rootSigFeature.HighestVersion),
					static_cast<uint32_t>(optionsHr),
					static_cast<uint32_t>(options0.ResourceBindingTier),
					static_cast<uint32_t>(options0.ResourceHeapTier));

				constexpr D3D12_ROOT_SIGNATURE_FLAGS kDirectIndexingFlags =
					D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED |
					D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
				D3D12_VERSIONED_ROOT_SIGNATURE_DESC fallbackRs = rs;
				fallbackRs.Desc_1_1.Flags &= ~kDirectIndexingFlags;

				Microsoft::WRL::ComPtr<ID3DBlob> fallbackBlob, fallbackErr;
				const HRESULT fallbackSerializeHr = D3DX12SerializeVersionedRootSignature(
					&fallbackRs,
					D3D_ROOT_SIGNATURE_VERSION_1_1,
					&fallbackBlob,
					&fallbackErr);
				HRESULT fallbackCreateHr = E_FAIL;
				if (SUCCEEDED(fallbackSerializeHr) && fallbackBlob) {
					Microsoft::WRL::ComPtr<ID3D12RootSignature> fallbackRoot;
					fallbackCreateHr = impl->pNativeDevice->CreateRootSignature(
						0,
						fallbackBlob->GetBufferPointer(),
						fallbackBlob->GetBufferSize(),
						IID_PPV_ARGS(&fallbackRoot));
				}

				const char* fallbackErrorText = (fallbackErr && fallbackErr->GetBufferPointer())
					? static_cast<const char*>(fallbackErr->GetBufferPointer())
					: "<no fallback serializer error>";
				spdlog::error(
					"DX12 CreatePipelineLayout fallback without direct heap indexing: serializeHr=0x{:08X}, createHr=0x{:08X}, fallbackFlags=0x{:X}, serializerError={}",
					static_cast<uint32_t>(fallbackSerializeHr),
					static_cast<uint32_t>(fallbackCreateHr),
					static_cast<uint32_t>(fallbackRs.Desc_1_1.Flags),
					fallbackErrorText);
				if (SUCCEEDED(fallbackCreateHr)) {
					spdlog::error(
						"DX12 CreatePipelineLayout probe: root signature succeeds only after removing direct heap indexing flags. This renderer requires ResourceDescriptorHeap[] and SamplerDescriptorHeap[] bindless access, so the current device/proxy is not compatible with the existing root signature model.");
				}

				D3D12_ROOT_SIGNATURE_DESC rsV10{};
				rsV10.NumParameters = static_cast<UINT>(paramsV10.size());
				rsV10.pParameters = paramsV10.data();
				rsV10.NumStaticSamplers = static_cast<UINT>(ssmps.size());
				rsV10.pStaticSamplers = ssmps.data();
				rsV10.Flags = rs.Desc_1_1.Flags;

				Microsoft::WRL::ComPtr<ID3DBlob> legacyBlob, legacyErr;
				const HRESULT legacySerializeHr = D3D12SerializeRootSignature(
					&rsV10,
					D3D_ROOT_SIGNATURE_VERSION_1,
					&legacyBlob,
					&legacyErr);
				HRESULT legacyCreateHr = E_FAIL;
				Microsoft::WRL::ComPtr<ID3D12RootSignature> legacyRoot;
				if (SUCCEEDED(legacySerializeHr) && legacyBlob) {
					legacyCreateHr = impl->pNativeDevice->CreateRootSignature(
						0,
						legacyBlob->GetBufferPointer(),
						legacyBlob->GetBufferSize(),
						IID_PPV_ARGS(&legacyRoot));
				}

				const char* legacyErrorText = (legacyErr && legacyErr->GetBufferPointer())
					? static_cast<const char*>(legacyErr->GetBufferPointer())
					: "<no legacy serializer error>";
				spdlog::error(
					"DX12 CreatePipelineLayout legacy v1.0 fallback: serializeHr=0x{:08X}, createHr=0x{:08X}, flags=0x{:X}, serializerError={}",
					static_cast<uint32_t>(legacySerializeHr),
					static_cast<uint32_t>(legacyCreateHr),
					static_cast<uint32_t>(rsV10.Flags),
					legacyErrorText);
				if (SUCCEEDED(legacyCreateHr) && legacyRoot) {
					spdlog::warn("DX12 CreatePipelineLayout: using legacy root signature v1.0 fallback after v1.1 CreateRootSignature failed");
					root = legacyRoot;
					hr = S_OK;
				}

				if (FAILED(hr)) {

				spdlog::error(
					"DX12 CreatePipelineLayout CreateRootSignature failed: hr=0x{:08X}, flags=0x{:X}, pushConstantCount={}, staticSamplerCount={}, blobSize={}",
					static_cast<uint32_t>(hr),
					static_cast<uint32_t>(rs.Desc_1_1.Flags),
					static_cast<uint32_t>(ld.pushConstants.size),
					static_cast<uint32_t>(ld.staticSamplers.size),
					blob ? blob->GetBufferSize() : 0);
				Dx12LogInfoQueueMessagesSince(impl->pNativeDevice.Get(), infoQueueStart, 16);
				RHI_FAIL(ToRHI(hr));
				}
			}

			Dx12PipelineLayout L(ld, impl);
			if (ld.pushConstants.size && ld.pushConstants.data) {
				L.pcs.assign(ld.pushConstants.data, ld.pushConstants.data + ld.pushConstants.size);
				// Build rcParams in the same order as params:
				L.rcParams.reserve(ld.pushConstants.size);
				for (uint32_t i = 0; i < ld.pushConstants.size; ++i) {
					const auto& pc = ld.pushConstants.data[i];
					L.rcParams.push_back(Dx12PipelineLayout::RootConstParam{
						pc.set,
						pc.binding,
						pc.num32BitValues,
						/*rootIndex=*/i,
						pc.type,
						pc.descriptorIndices
						});
				}
			}
			if (ld.staticSamplers.size && ld.staticSamplers.data) {
				L.staticSamplers.assign(ld.staticSamplers.data, ld.staticSamplers.data + ld.staticSamplers.size);
			}
			L.pushIndexTables = std::move(pushIndexTables);
			L.pushAddressBuffers = std::move(pushAddressBuffers);
			L.root = root;
			{
				// The pipeline cache keys pipelines by this hash (Dx12PipelineStreamKey).
				detail::Fnv1a64 rootHash;
				rootHash.Add(blob->GetBufferPointer(), blob->GetBufferSize());
				const uint64_t rootHashValue = rootHash.Value();
				root->SetPrivateData(kDx12RootSignatureHashGuid, sizeof(rootHashValue), &rootHashValue);
			}
			Dx12CaptureRootSignature(impl, root.Get(), blob.Get());
			auto handle = impl->pipelineLayouts.alloc(L);
			PipelineLayout ret(handle);
			ret.vt = &g_plvt;
			ret.impl = impl;
			out = MakePipelineLayoutPtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}

		static void CopyUtf8FromWide(const wchar_t* src, char* dst, size_t dstCap) {
			if (!dst || dstCap == 0) return;
			dst[0] = '\0';
			if (!src) return;
			int written = WideCharToMultiByte(
				CP_UTF8,
				0, src,
				-1, dst,
				static_cast<int>(dstCap),
				nullptr,
				nullptr);
			if (written <= 0) dst[0] = '\0';
			dst[dstCap - 1] = '\0';
		}

		inline std::vector<D3D_SHADER_MODEL> shaderModels = {
			D3D_SHADER_MODEL_6_10,
			D3D_SHADER_MODEL_6_9,
			D3D_SHADER_MODEL_6_8,
			D3D_SHADER_MODEL_6_7,
			D3D_SHADER_MODEL_6_6,
			D3D_SHADER_MODEL_6_5,
			D3D_SHADER_MODEL_6_4,
			D3D_SHADER_MODEL_6_3,
			D3D_SHADER_MODEL_6_2,
			D3D_SHADER_MODEL_6_1,
			D3D_SHADER_MODEL_6_0,
		};

		inline static D3D_SHADER_MODEL getHighestShaderModel(ID3D12Device* dev)
		{
			if (!dev) return D3D_SHADER_MODEL_6_0;

			for (const auto& model : shaderModels) {
				D3D12_FEATURE_DATA_SHADER_MODEL sm{};
				sm.HighestShaderModel = model;
				// A runtime that doesn't know the requested model fails the query; otherwise it
				// lowers HighestShaderModel to what the device supports.
				if (SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))) {
					return sm.HighestShaderModel;
				}
			}
			BreakIfDebugging(); // Nothing under 6_0 is supported
			return D3D_SHADER_MODEL_6_0;
		}

		// What BasicRHI's D3D12 backend cannot run without, past device creation (feature level 12_0 and ID3D12Device10):
		// - enhanced barriers: every barrier is recorded with ID3D12GraphicsCommandList7::Barrier, with no ResourceBarrier path.
		// - Shader Model 6.6 and resource binding tier 3: every root signature indexes the descriptor heaps directly
		//   (CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED), and the shaders read ResourceDescriptorHeap and SamplerDescriptorHeap.
		// The host's requirements add Int64ShaderOps. Depth clip off is core D3D12.
		static Result d_missingRequiredFeatures(const Device* d, const DeviceRequirements& requirements, std::vector<std::string>& out) noexcept
		{
			auto* impl = d ? static_cast<Dx12Device*>(d->impl) : nullptr;
			if (!impl || !impl->pNativeDevice) RHI_FAIL(Result::InvalidArgument);
			try {
				ID3D12Device* dev = impl->pNativeDevice.Get();
				D3D12_FEATURE_DATA_D3D12_OPTIONS opt0{};
				D3D12_FEATURE_DATA_D3D12_OPTIONS1 opt1{};
				D3D12_FEATURE_DATA_D3D12_OPTIONS12 opt12{};
				(void)dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opt0, sizeof(opt0));
				(void)dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &opt1, sizeof(opt1));
				(void)dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &opt12, sizeof(opt12));
				const D3D_SHADER_MODEL model = getHighestShaderModel(dev);
				std::string checks;
				const auto check = [&](bool present, std::string name) {
					checks += std::format("{}{} {}", checks.empty() ? "" : ", ", name, present ? "yes" : "MISSING");
					if (!present) out.push_back(std::move(name));
				};
				check(opt12.EnhancedBarriersSupported != FALSE, "enhanced barriers");
				check(model >= D3D_SHADER_MODEL_6_6, model >= D3D_SHADER_MODEL_6_6 ? std::string("Shader Model 6.6") :
					std::format("Shader Model 6.6 (the driver reports {}.{})", static_cast<uint32_t>(model) >> 4, static_cast<uint32_t>(model) & 0xF));
				check(opt0.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3, opt0.ResourceBindingTier >= D3D12_RESOURCE_BINDING_TIER_3
					? std::string("resource binding tier 3") : std::format("resource binding tier 3 (the device has tier {})", static_cast<int>(opt0.ResourceBindingTier)));
				if (requirements.int64ShaderOps) check(opt1.Int64ShaderOps != FALSE, "64-bit integer shader operations (Int64ShaderOps)");
				DXGI_ADAPTER_DESC1 adapterDesc{};
				if (impl->adapter) impl->adapter->GetDesc1(&adapterDesc);
				spdlog::info("D3D12 required features on '{}': {}", Dx12WideToUtf8(adapterDesc.Description), checks);
				return Result::Ok;
			} catch (...) {
				RHI_FAIL(Result::OutOfMemory);
			}
		}

		template<class T>
		concept HasPerPrimitiveVrs = requires(T t) { t.PerPrimitiveShadingRateSupportedWithViewportIndexing; };

		template<class T>
		concept HasAdditionalVrsRates = requires(T t) { t.AdditionalShadingRatesSupported; };

		// Tier 1 leaves reads of tiles without memory undefined.
		static bool Dx12ReservedBuffers(const Dx12Device* impl) noexcept {
			D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
			return SUCCEEDED(impl->pNativeDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options))) &&
				options.TiledResourcesTier >= D3D12_TILED_RESOURCES_TIER_2;
		}

		static Result d_queryFeatureInfo(const Device* d, FeatureInfoHeader* chain) noexcept
		{
			if (!d || !chain) return Result::InvalidArgument;

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl || !impl->pNativeDevice) return Result::Failed;

			ID3D12Device* dev = impl->pNativeDevice.Get();

			D3D12_FEATURE_DATA_D3D12_OPTIONS   opt0{};
			D3D12_FEATURE_DATA_D3D12_OPTIONS1  opt1{};
			D3D12_FEATURE_DATA_D3D12_OPTIONS3  opt3{};
			D3D12_FEATURE_DATA_D3D12_OPTIONS5  opt5{};
			D3D12_FEATURE_DATA_D3D12_OPTIONS6  opt6{};
			D3D12_FEATURE_DATA_D3D12_OPTIONS7  opt7{};
			D3D12_FEATURE_DATA_D3D12_OPTIONS9  opt9{};
			D3D12_FEATURE_DATA_D3D12_OPTIONS11 opt11{};
			D3D12_FEATURE_DATA_D3D12_OPTIONS12 opt12{};
			D3D12_FEATURE_DATA_D3D12_OPTIONS14 opt14{};
			D3D12_FEATURE_DATA_D3D12_OPTIONS16 opt16{};
			D3D12_FEATURE_DATA_D3D12_OPTIONS21 opt21{};
#if defined(D3D12_FEATURE_D3D12_TIGHT_ALIGNMENT)
			D3D12_FEATURE_DATA_TIGHT_ALIGNMENT ta{};
#endif

			// Note: if a CheckFeatureSupport fails, the struct stays zeroed => "unsupported".
			(void)dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &opt0, sizeof(opt0));
			(void)dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &opt1, sizeof(opt1));
			(void)dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &opt3, sizeof(opt3));
			(void)dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &opt5, sizeof(opt5));
			auto hasOptions6 = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS6, &opt6, sizeof(opt6)));
			auto hasOptions7 = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opt7, sizeof(opt7)));
			auto hasOptions9 = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &opt9, sizeof(opt9)));
			auto hasOptions11 = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS11, &opt11, sizeof(opt11)));
			auto hasOptions12 = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS12, &opt12, sizeof(opt12)));
			auto hasOptions14 = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS14, &opt14, sizeof(opt14)));
			auto hasOptions16 = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS16, &opt16, sizeof(opt16)));
			auto hasOptions21 = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS21, &opt21, sizeof(opt21)));
#if defined(D3D12_FEATURE_D3D12_TIGHT_ALIGNMENT)
			auto hasTightAlignment = SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_TIGHT_ALIGNMENT, &ta, sizeof(ta)));
#endif

			D3D12_FEATURE_DATA_SHADER_MODEL sm{};
			sm.HighestShaderModel = getHighestShaderModel(dev);

			// Architecture (UMA, etc.)
			D3D12_FEATURE_DATA_ARCHITECTURE1 arch{};
			arch.NodeIndex = 0;
			(void)dev->CheckFeatureSupport(D3D12_FEATURE_ARCHITECTURE1, &arch, sizeof(arch));

			bool gpuUploadHeapSupported = false;
			if (hasOptions16) {
				gpuUploadHeapSupported = opt16.GPUUploadHeapSupported;
			}

			bool tightAlignmentSupported = false;
#if defined(D3D12_FEATURE_D3D12_TIGHT_ALIGNMENT)
			if (hasTightAlignment) {
				tightAlignmentSupported = (ta.SupportTier >= D3D12_TIGHT_ALIGNMENT_TIER_1);
			}
#endif

			const bool createNotZeroedSupported = hasOptions7;

			const bool hasMeshShaders =
				(opt7.MeshShaderTier == D3D12_MESH_SHADER_TIER_1);

			// Tiers are ordered; drivers report newer tiers (e.g. 1.2) that include everything below.
			const bool hasRayTracingPipeline =
				(opt5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_0);

			const bool hasRayTracing11 =
				(opt5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1);

			const bool hasOpacityMicromaps =
				(opt5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_2);

			// A required part of shader model 6.9 with ray tracing, so the calls are valid even where the driver doesn't sort.
			D3D12_FEATURE_DATA_SHADER_MODEL serShaderModel{ D3D_SHADER_MODEL_6_9 };
			const bool hasShaderExecutionReordering = hasRayTracingPipeline
				&& SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &serShaderModel, sizeof(serShaderModel)))
				&& serShaderModel.HighestShaderModel >= D3D_SHADER_MODEL_6_9;
			D3D12_FEATURE_DATA_D3D12_OPTIONS22 options22{};
			const bool actuallyReorders = hasShaderExecutionReordering
				&& SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS22, &options22, sizeof(options22)))
				&& options22.ShaderExecutionReorderingActuallyReorders;

			// The cap, not the tier: tier 2.0 also needs opacity micromaps, which clusters can do without.
			const Dx12Device* raytracing2Device = static_cast<const Dx12Device*>(d ? d->impl : nullptr);
			D3D12_FEATURE_DATA_D3D12_OPTIONS_RAYTRACING2 optRaytracing2{};
			const bool hasRayTracing20 = raytracing2Device && raytracing2Device->pNativeDeviceRaytracing2
				&& SUCCEEDED(dev->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS_RAYTRACING2, &optRaytracing2, sizeof(optRaytracing2)))
				&& optRaytracing2.ClustersAndPTLASSupported;

			const bool hasVrsPerDraw =
				(opt6.VariableShadingRateTier == D3D12_VARIABLE_SHADING_RATE_TIER_1) ||
				(opt6.VariableShadingRateTier == D3D12_VARIABLE_SHADING_RATE_TIER_2);

			const bool hasVrsAttachment =
				(opt6.VariableShadingRateTier == D3D12_VARIABLE_SHADING_RATE_TIER_2);

			const bool unifiedResourceHeaps =
				(opt0.ResourceHeapTier == D3D12_RESOURCE_HEAP_TIER_2);

			const bool unboundedDescriptorTables =
				(opt0.ResourceBindingTier == D3D12_RESOURCE_BINDING_TIER_3);

			// Optional DX12 Options11-derived semantics
			bool derivativesInMeshAndTask = false;
			bool atomicInt64GroupShared = false;
			bool atomicInt64Typed = false;
			bool atomicInt64OnDescriptorHeapResources = false;
			if (hasOptions9) {
				derivativesInMeshAndTask = opt9.DerivativesInMeshAndAmplificationShadersSupported;
				atomicInt64GroupShared = opt9.AtomicInt64OnGroupSharedSupported;
				atomicInt64Typed = opt9.AtomicInt64OnTypedResourceSupported;
			}
			if (hasOptions11) {
				atomicInt64OnDescriptorHeapResources = opt11.AtomicInt64OnDescriptorHeapResourceSupported;
			}

			//Walk requested chain and fill
			for (FeatureInfoHeader* h = chain; h; h = h->pNext) {
				if (h->structSize < sizeof(FeatureInfoHeader))
					return Result::InvalidArgument;

				switch (h->sType) {
				case FeatureInfoStructType::AdapterInfo: {
					if (h->structSize < sizeof(AdapterFeatureInfo)) return Result::InvalidArgument;
					auto* out = reinterpret_cast<AdapterFeatureInfo*>(h);

					DXGI_ADAPTER_DESC3 desc{};
					if (impl->adapter && SUCCEEDED(impl->adapter->GetDesc3(&desc))) {
						CopyUtf8FromWide(desc.Description, out->name, sizeof(out->name));
						out->vendorId = desc.VendorId;
						out->deviceId = desc.DeviceId;
						out->dedicatedVideoMemory = desc.DedicatedVideoMemory;
						out->dedicatedSystemMemory = desc.DedicatedSystemMemory;
						out->sharedSystemMemory = desc.SharedSystemMemory;
						// IDXGIDevice is the one interface DXGI gives the driver's version for.
						LARGE_INTEGER driver{};
						if (SUCCEEDED(impl->adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &driver)))
							out->driverVersion = static_cast<uint64_t>(driver.QuadPart);
					}
					else {
						// Leave defaults if adapter unavailable.
						out->name[0] = '\0';
						out->vendorId = out->deviceId = 0;
						out->dedicatedVideoMemory = out->dedicatedSystemMemory = out->sharedSystemMemory = 0;
					}
				} break;

				case FeatureInfoStructType::Architecture: {
					if (h->structSize < sizeof(ArchitectureFeatureInfo)) return Result::InvalidArgument;
					auto* out = reinterpret_cast<ArchitectureFeatureInfo*>(h);
					out->uma = arch.UMA;
					out->cacheCoherentUMA = arch.CacheCoherentUMA;
					out->isolatedMMU = arch.IsolatedMMU;
					out->tileBasedRenderer = arch.TileBasedRenderer;
				} break;

				case FeatureInfoStructType::Features: {
					if (h->structSize < sizeof(ShaderFeatureInfo)) return Result::InvalidArgument;
					auto* out = reinterpret_cast<ShaderFeatureInfo*>(h);

					out->maxShaderModel = ToRHI(sm.HighestShaderModel);

					// Tier-derived semantics:
					out->unifiedResourceHeaps = unifiedResourceHeaps;
					out->unboundedDescriptorTables = unboundedDescriptorTables;

					// "Actual shader capability" bits:
					out->waveOps = opt1.WaveOps;
					out->int64ShaderOps = opt1.Int64ShaderOps;
					out->barycentrics = opt3.BarycentricsSupported;

					// Options11-derived bits (or false if not available):
					out->derivativesInMeshAndTaskShaders = derivativesInMeshAndTask;
					out->atomicInt64OnGroupShared = atomicInt64GroupShared;
					out->atomicInt64OnTypedResource = atomicInt64Typed;
					out->atomicInt64OnDescriptorHeapResources = atomicInt64OnDescriptorHeapResources;
					if (h->structVersion >= 2) {
						// D3D12's shader-visible heap limits: 1,000,000 CBV/SRV/UAV descriptors on every resource binding tier (tier 3 allows more, the
						// preferred capacity is this) and D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE samplers.
						out->maxShaderVisibleResourceDescriptors = 1000000u;
						out->maxShaderVisibleSamplerDescriptors = D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE;
					}
				} break;

				case FeatureInfoStructType::MeshShaders: {
					if (h->structSize < sizeof(MeshShaderFeatureInfo)) return Result::InvalidArgument;
					auto* out = reinterpret_cast<MeshShaderFeatureInfo*>(h);

					// DX12 exposes this as a single tier: if present, both mesh+amplification exist.
					out->meshShader = hasMeshShaders;
					out->taskShader = hasMeshShaders;

					// Derivatives support is independent (Options11). Only meaningful if mesh shaders exist.
					out->derivatives = hasMeshShaders && derivativesInMeshAndTask;
				} break;

				case FeatureInfoStructType::RayTracing: {
					if (h->structSize < sizeof(RayTracingFeatureInfo)) return Result::InvalidArgument;
					auto* out = reinterpret_cast<RayTracingFeatureInfo*>(h);

					// DXR tier -> semantic bits.
					out->pipeline = hasRayTracingPipeline;

					// DXR 1.1 implies inline raytracing
					out->rayQuery = hasRayTracing11;

					// Also a heuristic: "indirect trace" is not a single clean DX12 bit in core options;
					out->indirect = hasRayTracing11;
					out->accelerationStructure = hasRayTracingPipeline;
					out->accelerationStructureUpdate = hasRayTracingPipeline;
					out->accelerationStructureCompaction = hasRayTracingPipeline;
					out->accelerationStructureCopy = hasRayTracingPipeline;
					out->accelerationStructureSerialization = hasRayTracingPipeline;
					out->hostAccelerationStructureBuild = false;
					out->indirectAccelerationStructureBuild = false;
					out->pipelineLibrary = hasRayTracingPipeline;
					out->deferredHostOperations = false;
					out->shaderGroupHandleCaptureReplay = false;
					out->opacityMicromap = hasOpacityMicromaps;
					out->shaderExecutionReordering = hasShaderExecutionReordering;
					out->shaderExecutionReorderingActuallyReorders = actuallyReorders;
					out->gpuRtasOperations = hasRayTracing20;
					out->clusterAccelerationStructure = hasRayTracing20;
					out->clusterTemplates = hasRayTracing20;
					out->clusterTemplateIndexFetch = false;
					out->clusterAccelerationStructureSerialization = false;
					out->partitionedAccelerationStructure = hasRayTracing20;
					out->partitionTranslation = hasRayTracing20;
					out->partitionedAccelerationStructureSerialization = false;
					out->backendTier = hasRayTracing20 ? RayTracingBackendTier::DXR_2_0 : (hasRayTracing11 ? RayTracingBackendTier::DXR_1_1 : (hasRayTracingPipeline ? RayTracingBackendTier::DXR_1_0 : RayTracingBackendTier::None));
					out->shaderGroupHandleSize = hasRayTracingPipeline ? D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES : 0;
					out->shaderGroupHandleAlignment = hasRayTracingPipeline ? D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES : 0;
					out->shaderGroupBaseAlignment = hasRayTracingPipeline ? D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT : 0;
					out->shaderTableStrideAlignment = hasRayTracingPipeline ? D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT : 0;
					out->shaderTableMaxStride = hasRayTracingPipeline ? D3D12_RAYTRACING_MAX_SHADER_RECORD_STRIDE : 0;
					out->maxRayRecursionDepth = hasRayTracingPipeline ? D3D12_RAYTRACING_MAX_DECLARABLE_TRACE_RECURSION_DEPTH : 0;
					out->maxRayDispatchWidth = hasRayTracingPipeline ? D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS : 0;
					out->maxRayDispatchHeight = hasRayTracingPipeline ? D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS : 0;
					out->maxRayDispatchDepth = hasRayTracingPipeline ? D3D12_RAYTRACING_MAX_RAY_GENERATION_SHADER_THREADS : 0;
					out->maxGeometryCount = hasRayTracingPipeline ? D3D12_RAYTRACING_MAX_GEOMETRIES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE : 0;
					out->maxInstanceCount = hasRayTracingPipeline ? D3D12_RAYTRACING_MAX_INSTANCES_PER_TOP_LEVEL_ACCELERATION_STRUCTURE : 0;
					out->maxPrimitiveCount = hasRayTracingPipeline ? D3D12_RAYTRACING_MAX_PRIMITIVES_PER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE : 0;
					out->scratchAlignment = hasRayTracingPipeline ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT : 0;
					out->resultAlignment = hasRayTracingPipeline ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT : 0;
					out->maxClusterVertices = hasRayTracing20 ? 256u : 0u;
					out->maxClusterTriangles = hasRayTracing20 ? 256u : 0u;
					out->maxClusterGeometryIndex = hasRayTracing20 ? D3D12_RAYTRACING_MAXIMUM_GEOMETRY_INDEX : 0u;
					out->maxClusterUniqueGeometryCount = hasRayTracing20 ? 256u : 0u;
					out->maxPartitionCount = 0;
					out->clusterScratchAlignment = hasRayTracing20 ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT : 0;
					out->clusterAlignment = hasRayTracing20 ? D3D12_RAYTRACING_CLAS_BYTE_ALIGNMENT : 0;
					out->clusterTemplateAlignment = hasRayTracing20 ? D3D12_RAYTRACING_CLUSTER_TEMPLATE_BYTE_ALIGNMENT : 0;
					out->clusterBottomLevelAlignment = hasRayTracing20 ? D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT : 0;
					out->clusterTemplateBoundsAlignment = hasRayTracing20 ? D3D12_RAYTRACING_CLUSTER_TEMPLATE_BOUNDS_BYTE_ALIGNMENT : 0;
					if (h->structVersion >= 4)
						out->accelerationStructureViews = hasRayTracing11;
				} break;

				case FeatureInfoStructType::ShadingRate: {
					if (h->structSize < sizeof(ShadingRateFeatureInfo)) return Result::InvalidArgument;
					auto* out = reinterpret_cast<ShadingRateFeatureInfo*>(h);

					out->perDrawRate = hasVrsPerDraw;
					out->attachmentRate = hasVrsAttachment;

					// Only meaningful if attachmentRate.
					out->tileSize = hasVrsAttachment ? opt6.ShadingRateImageTileSize : 0;

					if constexpr (HasAdditionalVrsRates<decltype(opt6)>) {
						out->additionalRates = (opt6.AdditionalShadingRatesSupported != 0);
					}
					else {
						out->additionalRates = false;
					}

					if constexpr (HasPerPrimitiveVrs<decltype(opt6)>) {
						out->perPrimitiveRate = (opt6.PerPrimitiveShadingRateSupportedWithViewportIndexing != 0);
					}
					else {
						out->perPrimitiveRate = false;
					}
				} break;

				case FeatureInfoStructType::EnhancedBarriers: {
					if (h->structSize < sizeof(EnhancedBarriersFeatureInfo)) return Result::InvalidArgument;
					auto* out = reinterpret_cast<EnhancedBarriersFeatureInfo*>(h);

					if (hasOptions12) {
						out->enhancedBarriers = (opt12.EnhancedBarriersSupported != 0);
						out->relaxedFormatCasting = (opt12.RelaxedFormatCastingSupported != 0);
					}
					else {
						out->enhancedBarriers = false;
						out->relaxedFormatCasting = false;
					}
				} break;
				case FeatureInfoStructType::ResourceAllocation: {
					if (h->structSize < sizeof(ResourceAllocationFeatureInfo)) return Result::InvalidArgument;
					auto* out = reinterpret_cast<ResourceAllocationFeatureInfo*>(h);

					out->gpuUploadHeapSupported = gpuUploadHeapSupported;
					// A GPU upload heap is video memory the CPU can map, all of it (D3D12 needs resizable BAR for it).
					out->gpuUploadHeapBytes = 0;
					DXGI_ADAPTER_DESC3 adapterDesc{};
					if (gpuUploadHeapSupported && impl->adapter && SUCCEEDED(impl->adapter->GetDesc3(&adapterDesc)))
						out->gpuUploadHeapBytes = adapterDesc.DedicatedVideoMemory;
					out->tightAlignmentSupported = tightAlignmentSupported;
					out->createNotZeroedHeapSupported = createNotZeroedSupported;
					// Small buffers are packed when placed (Dx12Packs), so the allocator places them like any other resource. A committed
					// one would take 64 KiB.
					out->committedSmallBuffersPacked = false;
					if (h->structVersion >= 2)
						out->reservedBuffers = Dx12ReservedBuffers(impl);
					static std::atomic_flag logged;
					if (!logged.test_and_set()) {
						if (impl->packSmallBuffers)
							spdlog::info("DX12 resource allocation: tight alignment {}, GPU upload heaps {} ({} MB); buffers up to {} KiB are packed at {}-byte starts",
								tightAlignmentSupported ? "supported" : "not supported", gpuUploadHeapSupported ? "supported" : "not supported",
								out->gpuUploadHeapBytes >> 20, kPackedBufferMaxBytes / 1024, kPackedBufferAlignment);
						else
							spdlog::info("DX12 resource allocation: tight alignment {}, GPU upload heaps {} ({} MB); small buffers are not packed",
								tightAlignmentSupported ? "supported" : "not supported", gpuUploadHeapSupported ? "supported" : "not supported",
								out->gpuUploadHeapBytes >> 20);
					}
				} break;
				case FeatureInfoStructType::WorkGraphs: {
					if (h->structSize < sizeof(WorkGraphFeatureInfo)) return Result::InvalidArgument;
					auto* out = reinterpret_cast<WorkGraphFeatureInfo*>(h);
					if (hasOptions21) {
						out->computeNodes = (opt21.WorkGraphsTier != D3D12_WORK_GRAPHS_TIER_NOT_SUPPORTED);
						out->meshNodes = false; // DX12 does not expose mesh node support yet
					}
					else {
						out->computeNodes = false;
						out->meshNodes = false;
					}
					
				} break;
				case FeatureInfoStructType::IndirectCommands: {
					if (h->structSize < sizeof(IndirectCommandsFeatureInfo)) return Result::InvalidArgument;
					auto* out = reinterpret_cast<IndirectCommandsFeatureInfo*>(h);
					out->constantArguments = true;
					out->indexBufferArguments = true;
					out->pipelineSets = false;
					out->maxPipelineSetCount = 0;
					out->vertexBufferArguments = true;
					out->indirectBindings = false;
					out->maxSequenceCount = UINT32_MAX;  // ExecuteIndirect's MaxCommandCount has no device limit
					if (h->structVersion >= 3)
						out->countedDraws = true;  // ExecuteIndirect's count buffer is core D3D12
					if (h->structVersion >= 4) {
						out->constantBufferArguments = true;
						DXGI_ADAPTER_DESC3 adapterDesc{};
						constexpr UINT kNvidia = 0x10DE;
						out->fastConstantBufferArguments = impl->adapter && SUCCEEDED(impl->adapter->GetDesc3(&adapterDesc)) && adapterDesc.VendorId == kNvidia;
					}
				} break;
				case FeatureInfoStructType::FixedFunction: {
					if (h->structSize < sizeof(FixedFunctionFeatureInfo)) return Result::InvalidArgument;
					auto* out = reinterpret_cast<FixedFunctionFeatureInfo*>(h);
					out->dualSourceBlend = true;  // core D3D12
					out->logicOp = opt0.OutputMergerLogicOp != 0;
					out->depthClipDisable = true;  // core D3D12
					out->maxViewports = MAX_VIEWPORTS;
					if (h->structVersion >= 2)
						out->secondaryViewportScissor = false;  // bundles cannot set them (RSSetViewports, RSSetScissorRects)
					if (h->structVersion >= 3)
						out->stencilExport = opt0.PSSpecifiedStencilRefSupported != 0;
					if (h->structVersion >= 4)
						out->depthColorCopies = true;  // the formats of a pair share a typeless parent
				} break;
				case FeatureInfoStructType::LiveMemory: {
					if (h->structSize < sizeof(LiveMemoryFeatureInfo)) return Result::InvalidArgument;
					// What the backend created with memory of its own: committed resources, heaps, descriptor heaps and root
					// constant pages. Command allocators and pipelines are the driver's and are not counted.
					auto* out = reinterpret_cast<LiveMemoryFeatureInfo*>(h);
					out->counted = true;
					for (uint32_t site = 0; site < kLiveSites; ++site)
						for (uint32_t kind = 0; kind < kLiveKinds; ++kind) {
							out->bytes[site][kind] = g_dx12LiveBytes[site][kind].load(std::memory_order_relaxed);
							out->allocations[site][kind] = g_dx12LiveCount[site][kind].load(std::memory_order_relaxed);
						}
				} break;
				default:
					// Unknown sType: ignore
					break;
				}
			}

			return Result::Ok;
		}

		static Result d_queryVideoMemoryInfo(
			const Device* d,
			uint32_t nodeIndex,
			MemorySegmentGroup segmentGroup,
			VideoMemoryInfo& out) noexcept
		{
			if (!d) return Result::InvalidArgument;

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl || !impl->adapter) return Result::Failed;

			ComPtr<IDXGIAdapter3> a3;
			HRESULT hr = impl->adapter.As(&a3);
			if (FAILED(hr) || !a3) return Result::Unsupported;

			DXGI_MEMORY_SEGMENT_GROUP dxGroup = DXGI_MEMORY_SEGMENT_GROUP_LOCAL;
			switch (segmentGroup) {
			case MemorySegmentGroup::Local:    dxGroup = DXGI_MEMORY_SEGMENT_GROUP_LOCAL; break;
			case MemorySegmentGroup::NonLocal: dxGroup = DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL; break;
			default: return Result::InvalidArgument;
			}

			DXGI_QUERY_VIDEO_MEMORY_INFO info{};
			hr = a3->QueryVideoMemoryInfo(nodeIndex, dxGroup, &info);

			if (FAILED(hr)) {
				return ToRHI(hr);
			}

			out.budgetBytes = info.Budget;
			// For tests: BASICRHI_LOCAL_BUDGET_MIB=<n> reads the local budget as at most n MiB, as on a smaller card (the Vulkan
			// device also refuses allocations past it; here only the budget changes).
			if (dxGroup == DXGI_MEMORY_SEGMENT_GROUP_LOCAL) {
				static const uint64_t testCap = [] {
					char value[32]{};
					return GetEnvironmentVariableA("BASICRHI_LOCAL_BUDGET_MIB", value, sizeof(value)) > 0 ? std::strtoull(value, nullptr, 10) << 20 : 0ull;
				}();
				if (testCap) out.budgetBytes = (std::min)(out.budgetBytes, testCap);
			}
			out.currentUsageBytes = info.CurrentUsage;
			out.availableForReservationBytes = info.AvailableForReservation;
			out.currentReservationBytes = info.CurrentReservation;
			return Result::Ok;
		}

		static void d_destroyPipelineLayout(DeviceDeletionContext* d, PipelineLayoutHandle h) noexcept {
			dx12_detail::Dev(d)->pipelineLayouts.free(h);
		}

		/** @brief The bytes one indirect argument takes in a command. */
		static uint32_t Dx12IndirectArgBytes(const D3D12_INDIRECT_ARGUMENT_DESC& a_arg) noexcept {
			switch (a_arg.Type) {
			case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW: return sizeof(D3D12_DRAW_ARGUMENTS);
			case D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED: return sizeof(D3D12_DRAW_INDEXED_ARGUMENTS);
			case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH: return sizeof(D3D12_DISPATCH_ARGUMENTS);
			case D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW: return sizeof(D3D12_VERTEX_BUFFER_VIEW);
			case D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW: return sizeof(D3D12_INDEX_BUFFER_VIEW);
			case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT: return 4u * a_arg.Constant.Num32BitValuesToSet;
			case D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW:
			case D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW:
			case D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW: return sizeof(D3D12_GPU_VIRTUAL_ADDRESS);
			case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS: return sizeof(D3D12_DISPATCH_RAYS_DESC);
			case D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH: return sizeof(D3D12_DISPATCH_MESH_ARGUMENTS);
			default: return 0;
			}
		}

		static bool FillDx12Arg(const IndirectArg& a, D3D12_INDIRECT_ARGUMENT_DESC& out) {
			switch (a.kind) {
			case IndirectArgKind::Constant:
				out.Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
				out.Constant.RootParameterIndex = a.u.rootConstants.rootIndex;
				out.Constant.DestOffsetIn32BitValues = a.u.rootConstants.destOffset32;
				out.Constant.Num32BitValuesToSet = a.u.rootConstants.num32;
				return true;
			case IndirectArgKind::ConstantBuffer:
				// d_createCommandSignature finds the root parameter in the layout.
				out.Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW;
				return true;
			case IndirectArgKind::DispatchMesh:
				out.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;
				return true;
			case IndirectArgKind::Dispatch:
				out.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
				return true;
			case IndirectArgKind::DispatchRays:
				out.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
				return true;
			case IndirectArgKind::Draw:
				out.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;
				return true;
			case IndirectArgKind::DrawIndexed:
				out.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
				return true;
			case IndirectArgKind::VertexBuffer:
				out.Type = D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW;
				out.VertexBuffer.Slot = a.u.vertexBuffer.slot; return true;
			case IndirectArgKind::IndexBuffer:
				out.Type = D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW;
				return true;
			default: return false;
			}
		}

		static ID3D12CommandSignature* Dx12DispatchRaysIndirectSignature(Dx12Device* impl) noexcept {
			if (!impl || !impl->pNativeDevice) {
				return nullptr;
			}
			std::call_once(impl->dispatchRaysIndirectOnce, [impl] {
				D3D12_INDIRECT_ARGUMENT_DESC arg{};
				arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS;
				D3D12_COMMAND_SIGNATURE_DESC desc{};
				desc.ByteStride = sizeof(D3D12_DISPATCH_RAYS_DESC);
				desc.NumArgumentDescs = 1;
				desc.pArgumentDescs = &arg;
				if (const HRESULT hr = impl->pNativeDevice->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&impl->dispatchRaysIndirectSignature)); FAILED(hr))
					spdlog::error("DX12: the indirect ray dispatch signature could not be made (hr=0x{:08X})", static_cast<uint32_t>(hr));
			});
			return impl->dispatchRaysIndirectSignature.Get();
		}

		static Result d_createCommandSignature(Device* d,
			const CommandSignatureDesc& cd,
			const PipelineLayoutHandle layout, CommandSignaturePtr& out) noexcept
		{
			auto* impl = static_cast<Dx12Device*>(d->impl);

			// D3D12 has no per-command pipeline switch (IndirectPipelineSet is Vulkan only).
			if (cd.pipelineSet.valid()) {
				RHI_FAIL(Result::Unsupported);
			}
			for (uint32_t i = 0; i < cd.args.size; ++i) {
				if (cd.args.data[i].kind == IndirectArgKind::PipelineIndex) {
					RHI_FAIL(Result::Unsupported);
				}
			}

			std::vector<D3D12_INDIRECT_ARGUMENT_DESC> dxArgs(cd.args.size);
			bool hasRoot = false;
			bool hasDispatchMesh = false;
			for (uint32_t i = 0; i < cd.args.size; ++i) {
				if (!FillDx12Arg(cd.args.data[i], dxArgs[i])) {
					RHI_FAIL(Result::InvalidArgument);
				}
				hasRoot |= (cd.args.data[i].kind == IndirectArgKind::Constant) || (cd.args.data[i].kind == IndirectArgKind::ConstantBuffer);
				hasDispatchMesh |= (cd.args.data[i].kind == IndirectArgKind::DispatchMesh);
			}

			if (hasDispatchMesh) {
				D3D12_FEATURE_DATA_D3D12_OPTIONS7 opt7{};
				const HRESULT featureHr = impl->pNativeDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7, &opt7, sizeof(opt7));
				if (FAILED(featureHr) || opt7.MeshShaderTier == D3D12_MESH_SHADER_TIER_NOT_SUPPORTED) {
					spdlog::error(
						"DX12 CreateCommandSignature rejected mesh-dispatch indirect signature: featureHr=0x{:08X} meshShaderTier={} byteStride={} argCount={}",
						static_cast<uint32_t>(featureHr),
						static_cast<uint32_t>(opt7.MeshShaderTier),
						cd.byteStride,
						cd.args.size);
					RHI_FAIL(Result::Unsupported);
				}
			}

			ID3D12RootSignature* rs = nullptr;
			if (hasRoot) {
				auto* L = impl->pipelineLayouts.get(layout);
				if (!L || !L->root) {
					RHI_FAIL(Result::InvalidArgument);
				}
				for (uint32_t i = 0; i < cd.args.size; ++i) {
					if (cd.args.data[i].kind == IndirectArgKind::ConstantBuffer) {
						const auto& buffer = cd.args.data[i].u.constantBuffer;
						const auto found = std::find_if(L->pushAddressBuffers.begin(), L->pushAddressBuffers.end(),
							[&](const auto& entry) { return entry.set == buffer.set && entry.binding == buffer.binding; });
						if (found == L->pushAddressBuffers.end()) {
							spdlog::error("DX12 CreateCommandSignature: constant buffer arg {} names space {} register {}, which no PushAddress range of the layout holds",
								i, buffer.set, buffer.binding);
							RHI_FAIL(Result::InvalidArgument);
						}
						dxArgs[i].ConstantBufferView.RootParameterIndex = found->rootIndex;
						continue;
					}
					if (cd.args.data[i].kind != IndirectArgKind::Constant) {
						continue;
					}

					const uint32_t rootIndex = cd.args.data[i].u.rootConstants.rootIndex;
					if (rootIndex >= L->rcParams.size()) {
						spdlog::error(
							"DX12 CreateCommandSignature: root constant arg {} targets invalid root parameter slot {}",
							i,
							rootIndex);
						RHI_FAIL(Result::InvalidArgument);
					}

					if (L->rcParams[rootIndex].type != PushConstantRangeType::RootConstants32) {
						spdlog::error(
							"DX12 CreateCommandSignature: root constant arg {} targets emulated root-constant slot {} (set={}, binding={})",
							i,
							rootIndex,
							L->rcParams[rootIndex].set,
							L->rcParams[rootIndex].binding);
						RHI_FAIL(Result::InvalidArgument);
					}

					// A push index slot is pass-wide: the command list sets its table when the slot is pushed, which an
					// indirect command cannot do.
					const auto& constants = cd.args.data[i].u.rootConstants;
					for (const auto& table : L->pushIndexTables) {
						if (table.pushRootIndex == rootIndex && table.dword >= constants.destOffset32 &&
							table.dword - constants.destOffset32 < constants.num32) {
							spdlog::error(
								"DX12 CreateCommandSignature: root constant arg {} writes dword {} of root parameter {}, a push index slot (pass-wide)",
								i,
								table.dword,
								rootIndex);
							RHI_FAIL(Result::InvalidArgument);
						}
					}
					// A pushed address's root view is set by the command list, so a command that writes the address alone would still
					// read the buffer pushed before.
					for (const auto& buffer : L->pushAddressBuffers) {
						if (buffer.pushRootIndex == rootIndex && uint64_t(buffer.dword) + 2 > constants.destOffset32 &&
							buffer.dword < uint64_t(constants.destOffset32) + constants.num32) {
							spdlog::error("DX12 CreateCommandSignature: root constant arg {} writes the address of push address buffer space {} register {}; "
								"use an IndirectArgKind::ConstantBuffer argument", i, buffer.set, buffer.binding);
							RHI_FAIL(Result::InvalidArgument);
						}
					}
				}
				rs = L->root.Get();
			}

			D3D12_COMMAND_SIGNATURE_DESC desc{};
			desc.pArgumentDescs = dxArgs.data();
			desc.NumArgumentDescs = static_cast<UINT>(dxArgs.size());
			desc.ByteStride = cd.byteStride;

			Microsoft::WRL::ComPtr<ID3D12CommandSignature> cs;
			if (const auto hr = impl->pNativeDevice->CreateCommandSignature(&desc, rs, IID_PPV_ARGS(&cs)); FAILED(hr)) {
				spdlog::error(
					"DX12 CreateCommandSignature failed: hr=0x{:08X} byteStride={} argCount={} hasRoot={} hasDispatchMesh={} rootSignature={}",
					static_cast<uint32_t>(hr),
					cd.byteStride,
					dxArgs.size(),
					hasRoot,
					hasDispatchMesh,
					static_cast<const void*>(rs));
				Dx12LogInfoQueueMessagesSince(impl->pNativeDevice.Get(), 0, 32);
				RHI_FAIL(ToRHI(hr));
			}
			Dx12CommandSignature s(cs, cd.byteStride, impl);
			for (uint32_t i = 0; i < cd.args.size; ++i) {
				s.setsRootConstants |= cd.args.data[i].kind == IndirectArgKind::Constant;
				s.setsConstantBuffers |= cd.args.data[i].kind == IndirectArgKind::ConstantBuffer;
			}
			for (const auto& arg : dxArgs)
				s.commandBytes += Dx12IndirectArgBytes(arg);
			Dx12CaptureCommandSignature(impl, cs.Get(), dxArgs);
			const auto handle = impl->commandSignatures.alloc(s);
			CommandSignature ret(handle);
			ret.vt = &g_csvt;
			ret.impl = impl;
			out = MakeCommandSignaturePtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}

		static void d_destroyCommandSignature(DeviceDeletionContext* d, CommandSignatureHandle h) noexcept {
			dx12_detail::Dev(d)->commandSignatures.free(h);
		}

		// ---- Packed buffers (Dx12Packs) ----

		static std::string Dx12ObjectName(ID3D12Object* a_object) noexcept;

		/** @brief A buffer's name for logs: a packed buffer's rhi name, else its resource's. */
		static std::string Dx12BufferName(const Dx12Resource& a_buffer) noexcept {
			if (a_buffer.packed)
				return a_buffer.name.empty() ? std::string("(unnamed packed buffer)") : a_buffer.name;
			return Dx12ObjectName(a_buffer.res.Get());
		}

		/**
		 * @brief One of a heap's shared buffers, made the first time a packed buffer asks. a_alias picks the second one, for copies
		 * between two packed buffers of the heap. Null when the heap cannot hold one.
		 */
		static ID3D12Resource* Dx12HeapSpanBuffer(Dx12Device* impl, Dx12HeapSpan& a_span, bool a_alias) noexcept {
			std::scoped_lock lock(a_span.lock);
			auto& slot = a_alias ? a_span.alias : a_span.primary;
			if (slot)
				return slot.Get();
			if (!a_span.heap)
				return nullptr;
			const D3D12_HEAP_DESC heapDesc = a_span.heap->GetDesc();
			if (heapDesc.Flags & D3D12_HEAP_FLAG_DENY_BUFFERS) {
				spdlog::error("DX12 packed buffers: a heap that denies buffers was asked for a packed buffer");
				return nullptr;
			}
			// Upload and readback heaps take no unordered access. Elsewhere the shared buffer allows it, for the buffers that ask.
			const D3D12_HEAP_TYPE type = heapDesc.Properties.Type;
			const D3D12_RESOURCE_FLAGS flags = (type == D3D12_HEAP_TYPE_UPLOAD || type == D3D12_HEAP_TYPE_READBACK) ? D3D12_RESOURCE_FLAG_NONE
			                                                                                                         : D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			// A heap is a whole number of 64 KiB pages; the shared buffer covers those.
			const uint64_t width = heapDesc.SizeInBytes & ~uint64_t(D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT - 1);
			const D3D12_RESOURCE_DESC1 desc = MakeBufferDesc1(width, flags);
			Microsoft::WRL::ComPtr<ID3D12Resource> res;
			const HRESULT hr = impl->pNativeDevice->CreatePlacedResource2(a_span.heap.Get(), 0, &desc, D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, 0, nullptr,
				IID_PPV_ARGS(&res));
			if (FAILED(hr)) {
				spdlog::error("DX12 packed buffers: the shared buffer of a {} MiB heap could not be made (hr 0x{:08X})", width >> 20, static_cast<uint32_t>(hr));
				return nullptr;
			}
			res->SetName(a_alias ? L"BasicRHI packed buffers (copy source alias)" : L"BasicRHI packed buffers");
			// A host-visible heap stays mapped for its shared buffer's life. A packed buffer's Map is then its start in that mapping:
			// mapping and unmapping the heap's whole buffer on each small buffer's upload would map the whole heap each time.
			const bool hostVisible = type == D3D12_HEAP_TYPE_UPLOAD || type == D3D12_HEAP_TYPE_READBACK || type == D3D12_HEAP_TYPE_GPU_UPLOAD ||
				(type == D3D12_HEAP_TYPE_CUSTOM && heapDesc.Properties.CPUPageProperty != D3D12_CPU_PAGE_PROPERTY_NOT_AVAILABLE);
			if (!a_alias && hostVisible) {
				void* mapped = nullptr;
				if (FAILED(res->Map(0, nullptr, &mapped)) || !mapped) {
					spdlog::error("DX12 packed buffers: the shared buffer of a host-visible heap could not be mapped");
					return nullptr;
				}
				a_span.mapped = static_cast<uint8_t*>(mapped);
			}
			a_span.flags = flags;
			a_span.size = width;
			slot = std::move(res);
			return slot.Get();
		}

		/** @brief The second shared buffer of a packed buffer's heap, to copy from when the destination is in the same heap. */
		static ID3D12Resource* Dx12HeapSpanAlias(Dx12Device* impl, const Dx12Resource& a_buffer) noexcept {
			return a_buffer.packed && a_buffer.span ? Dx12HeapSpanBuffer(impl, *a_buffer.span, true) : nullptr;
		}

		/**
		 * @brief The elements a view of a packed buffer starts past, for its start in the shared buffer: views count in elements, so
		 * the start must be a whole number of them. False (and logged) when it is not. 0 for a buffer of its own.
		 */
		static bool Dx12PackedFirstElement(const Dx12Resource& a_buffer, BufferViewKind a_kind, uint32_t a_stride, Format a_format, const char* a_view,
			uint64_t& a_first) noexcept {
			a_first = 0;
			const uint64_t base = a_buffer.BufferOffset();
			if (base == 0)
				return true;
			const uint64_t unit = a_kind == BufferViewKind::Raw ? 4u : a_kind == BufferViewKind::Structured ? a_stride : FormatByteSize(a_format);
			if (unit == 0 || base % unit != 0) {
				spdlog::error("DX12 {} of packed buffer '{}': its start {} is not a whole number of {}-byte elements; make it with RF_OwnResource", a_view,
					Dx12BufferName(a_buffer), base, unit);
				return false;
			}
			a_first = base / unit;
			return true;
		}

		// ---- Capture tables (rhi_interop.h, EnableCaptureTables) ----

		/** @brief Records what a descriptor write put at a_dst, when the capture tables are on. */
		static void Dx12CaptureSlot(Dx12Device* impl, D3D12_CPU_DESCRIPTOR_HANDLE a_dst, rhi::dx12::DescriptorSlotKind a_kind, ID3D12Resource* a_resource,
			const void* a_desc, size_t a_bytes) noexcept {
			auto& tables = impl->capture;
			if (!tables.enabled.load(std::memory_order_relaxed))
				return;
			Dx12CaptureTables::Slot slot{};
			slot.kind = a_kind;
			slot.resource = a_resource;
			std::memcpy(slot.desc, a_desc, (std::min)(a_bytes, sizeof(slot.desc)));
			std::lock_guard lock(tables.mutex);
			tables.slots[a_dst.ptr] = std::move(slot);
		}
		/** @brief Records descriptors copied to consecutive slots, when the capture tables are on. */
		static void Dx12CaptureCopiedSlots(Dx12Device* impl, const Dx12DescriptorHeap& a_heap, uint32_t a_first, Span<uint32_t> a_sources) noexcept {
			auto& tables = impl->capture;
			if (!tables.enabled.load(std::memory_order_relaxed))
				return;
			std::lock_guard lock(tables.mutex);
			for (uint32_t i = 0; i < a_sources.size; ++i)
				if (const auto from = tables.slots.find(a_heap.cpuStart.ptr + SIZE_T(a_sources.data[i]) * a_heap.inc); from != tables.slots.end()) {
					auto slot = from->second;
					tables.slots[a_heap.cpuStart.ptr + SIZE_T(a_first + i) * a_heap.inc] = std::move(slot);
				}
		}
		static void Dx12NoteSlot(Dx12Device* impl, D3D12_CPU_DESCRIPTOR_HANDLE a_dst, rhi::dx12::DescriptorSlotKind a_kind, ID3D12Resource* a_resource,
			const void* a_desc, size_t a_bytes) noexcept {
			Dx12KeptNoteSlot(a_dst.ptr, a_resource, "view");
			Dx12CaptureSlot(impl, a_dst, a_kind, a_resource, a_desc, a_bytes);
		}
		static_assert(sizeof(D3D12_SHADER_RESOURCE_VIEW_DESC) <= 64 && sizeof(D3D12_UNORDERED_ACCESS_VIEW_DESC) <= 64 &&
			sizeof(D3D12_CONSTANT_BUFFER_VIEW_DESC) <= 64 && sizeof(D3D12_SAMPLER_DESC) <= 64);
		/** @brief A slot's place in its heap's SRV copies (Dx12SrvCopies), or none. */
		struct Dx12SrvCopySlot {
			Dx12SrvCopies* copies = nullptr;
			uint32_t slot = 0;
			D3D12_CPU_DESCRIPTOR_HANDLE place{};
		};
		static void Dx12CreateSrv(Dx12Device* impl, ID3D12Resource* a_resource, const D3D12_SHADER_RESOURCE_VIEW_DESC* a_desc, D3D12_CPU_DESCRIPTOR_HANDLE a_dst,
			const Dx12SrvCopySlot& a_copy = {}) noexcept {
			impl->pNativeDevice->CreateShaderResourceView(a_resource, a_desc, a_dst);
			if (a_copy.copies) {
				impl->pNativeDevice->CreateShaderResourceView(a_resource, a_desc, a_copy.place);
				a_copy.copies->Made(a_copy.slot);
			}
			Dx12NoteSlot(impl, a_dst, rhi::dx12::DescriptorSlotKind::Srv, a_resource, a_desc, sizeof(*a_desc));
		}
		static void Dx12CreateUav(Dx12Device* impl, ID3D12Resource* a_resource, ID3D12Resource* a_counter, const D3D12_UNORDERED_ACCESS_VIEW_DESC* a_desc,
			D3D12_CPU_DESCRIPTOR_HANDLE a_dst) noexcept {
			impl->pNativeDevice->CreateUnorderedAccessView(a_resource, a_counter, a_desc, a_dst);
			Dx12NoteSlot(impl, a_dst, rhi::dx12::DescriptorSlotKind::Uav, a_resource, a_desc, sizeof(*a_desc));
		}

		// ---- Buffer view refs (rhi_shader_abi.h) ----

		static void Dx12RawBufferViews(Dx12Device* impl, ID3D12Resource* resource, uint64_t bytes, bool unordered,
			D3D12_CPU_DESCRIPTOR_HANDLE srv, D3D12_CPU_DESCRIPTOR_HANDLE uav, uint64_t start = 0) noexcept {
			D3D12_SHADER_RESOURCE_VIEW_DESC s{};
			s.Format = DXGI_FORMAT_R32_TYPELESS;
			s.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			s.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			s.Buffer.FirstElement = start / 4;
			s.Buffer.NumElements = static_cast<UINT>((std::min<uint64_t>)(bytes / 4, UINT32_MAX));
			s.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			Dx12CreateSrv(impl, resource, &s, srv);
			D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
			u.Format = DXGI_FORMAT_R32_TYPELESS;
			u.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			u.Buffer.FirstElement = s.Buffer.FirstElement;
			u.Buffer.NumElements = s.Buffer.NumElements;
			u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
			// Without UAV access the slot holds a null view: a store through it is dropped.
			Dx12CreateUav(impl, unordered ? resource : nullptr, nullptr, &u, uav);
		}

		/** @brief Device creation: pairs can be written once the client sets its heap (Device::SetBufferViewRefSlots). */
		static void Dx12InitViewRefs(Dx12Device* impl) noexcept {
			auto& r = impl->viewRefs;
			r.increment = impl->pNativeDevice->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			r.ready = true;
			spdlog::info("DX12 buffer view refs: pairs go in the client's heap (Device::SetBufferViewRefSlots)");
		}

		/**
		 * @brief Writes the pair at `slot` in the client's heap: raw views of `resource`, or null views for a null resource.
		 * Under the write lock.
		 */
		static void Dx12WriteViewRefPair(Dx12Device* impl, uint32_t slot, ID3D12Resource* resource, uint64_t bytes, bool unordered, uint64_t start = 0) noexcept {
			auto& r = impl->viewRefs;
			D3D12_CPU_DESCRIPTOR_HANDLE srv = r.heapStart;
			srv.ptr += SIZE_T(slot) * r.increment;
			D3D12_CPU_DESCRIPTOR_HANDLE uav = srv;
			uav.ptr += r.increment;
			Dx12RawBufferViews(impl, resource, bytes, unordered, srv, uav, start);
		}

		/** @brief Forgets every pair and the heap, without giving slots back. Under the write lock. */
		static void Dx12DropViewRefs(Dx12Device* impl, const char* why) noexcept {
			auto& r = impl->viewRefs;
			if (!r.pairByResource.empty())
				spdlog::warn("DX12 buffer view refs: {} pairs dropped ({}); refs already handed out no longer name their buffers", r.pairByResource.size(), why);
			r.pairByResource.clear();
			r.heap = {};
			r.heapStart = {};
			r.heapCapacity = 0;
			r.source = {};
			r.loggedFull = false;
		}

		static bool Dx12SameHeap(DescriptorHeapHandle a, DescriptorHeapHandle b) noexcept {
			return a.index == b.index && a.generation == b.generation;
		}

		static Result Dx12SetViewRefSlots(Dx12Device* impl, DescriptorHeapHandle heap, const BufferViewRefSlotSource& source) noexcept {
			if (!impl || !impl->viewRefs.ready)
				return Result::Unsupported;
			auto& r = impl->viewRefs;
			const Dx12DescriptorHeap* H = heap.valid() ? impl->descHeaps.get(heap) : nullptr;
			if (heap.valid() && (!H || H->type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || !H->shaderVisible || !source.allocatePair || !source.releasePair)) {
				spdlog::error("DX12 SetBufferViewRefSlots: not a shader-visible resource heap, or a source without both functions");
				RHI_FAIL(Result::InvalidArgument);
			}
			std::unique_lock write(r.lock);
			Dx12DropViewRefs(impl, heap.valid() ? "the pair heap changed" : "the pair heap was cleared");
			if (H) {
				r.heap = heap;
				r.heapStart = H->cpuStart;
				r.heapCapacity = H->heap->GetDesc().NumDescriptors;
				r.source = source;
				spdlog::info("DX12 buffer view refs: pairs go in heap {}:{} ({} descriptors)", heap.index, heap.generation, r.heapCapacity);
			}
			return Result::Ok;
		}

		static uint64_t Dx12ViewRefKey(ResourceHandle handle) noexcept {
			return (uint64_t(handle.generation) << 32) | handle.index;
		}

		/** @brief What a buffer's pair describes. */
		struct Dx12ViewRefSource {
			ID3D12Resource* resource = nullptr;
			uint64_t width = 0;
			uint64_t start = 0;
			bool unordered = false;
		};

		/** @brief The views a buffer's pair holds. False for a buffer that gets no pair: not a live buffer, a readback buffer, empty. */
		static bool Dx12ViewRefSourceOf(Dx12Device* impl, ResourceHandle handle, Dx12ViewRefSource& out) noexcept {
			Dx12Resource* resource = impl->resources.get(handle);
			if (!resource || !resource->res || resource->kind != Dx12ResourceKind::Buffer)
				return false;
			D3D12_HEAP_PROPERTIES heapProperties{};
			D3D12_HEAP_FLAGS heapFlags{};
			if (!resource->reserved && SUCCEEDED(resource->res->GetHeapProperties(&heapProperties, &heapFlags)) && heapProperties.Type == D3D12_HEAP_TYPE_READBACK)
				return false;
			const D3D12_RESOURCE_DESC desc = resource->res->GetDesc();
			out.resource = resource->res.Get();
			out.width = resource->packed ? resource->buf.size : desc.Width;
			out.start = resource->BufferOffset();
			out.unordered = ((resource->packed ? resource->packedFlags : desc.Flags) & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;
			return out.width != 0;
		}

		/**
		 * @brief A buffer's pair, made the first time it is asked for. Readback buffers have no shader views and get none. The slots
		 * come from the client's allocator, called outside the lock.
		 */
		static BufferViewRef Dx12ViewRef(Dx12Device* impl, GpuBufferAddress address) noexcept {
			if (!impl || !impl->viewRefs.ready || !address.buffer.valid() || address.offset > UINT32_MAX)
				return {};
			auto& r = impl->viewRefs;
			const uint64_t key = Dx12ViewRefKey(address.buffer);
			const auto refAt = [&](uint32_t slot) { return BufferViewRef{ slot, static_cast<uint32_t>(address.offset) }; };
			DescriptorHeapHandle heap{};
			BufferViewRefSlotSource source{};
			{
				std::shared_lock read(r.lock);
				if (const auto found = r.pairByResource.find(key); found != r.pairByResource.end())
					return refAt(found->second);
				if (!r.heap.valid())
					return {};
				heap = r.heap;
				source = r.source;
			}
			Dx12ViewRefSource view{};
			if (!Dx12ViewRefSourceOf(impl, address.buffer, view))
				return {};
			const uint32_t slot = source.allocatePair(source.user);
			if (slot == 0) {
				std::unique_lock write(r.lock);
				if (!r.loggedFull) {
					r.loggedFull = true;
					spdlog::error("DX12 buffer view refs: the heap has no two adjacent free slots; further buffers have no view ref until slots are freed");
				}
				return {};
			}
			BufferViewRef ref{};
			bool kept = false;
			{
				std::unique_lock write(r.lock);
				if (!Dx12SameHeap(r.heap, heap) || slot + 1 >= r.heapCapacity) {
					// The heap changed while the slots were allocated (they belong to the old source), or the allocator overran it.
				} else if (const auto found = r.pairByResource.find(key); found != r.pairByResource.end()) {
					ref = refAt(found->second);  // another thread made it meanwhile
				} else {
					Dx12WriteViewRefPair(impl, slot, view.resource, view.width, view.unordered, view.start);
					notes::NoteBufferViewRef({ r.heap, slot }, address.buffer);
					r.pairByResource.emplace(key, slot);
					kept = true;
					ref = refAt(slot);
				}
			}
			if (!kept)
				source.releasePair(source.user, slot);
			return ref;
		}

		/**
		 * @brief Gives `from`'s pair to `to`. The views are written for `to` in place, and the key moves. The caller guarantees no
		 * GPU work reads the pair meanwhile.
		 */
		static Result Dx12RetargetViewRef(Dx12Device* impl, ResourceHandle from, ResourceHandle to) noexcept {
			if (!impl || !impl->viewRefs.ready)
				return Result::Unsupported;
			if (!from.valid() || !to.valid())
				return Result::InvalidArgument;
			auto& r = impl->viewRefs;
			const uint64_t fromKey = Dx12ViewRefKey(from);
			const uint64_t toKey = Dx12ViewRefKey(to);
			if (fromKey == toKey)
				return Result::Ok;
			Dx12ViewRefSource source{};
			const bool sourced = Dx12ViewRefSourceOf(impl, to, source);
			std::unique_lock write(r.lock);
			const auto found = r.pairByResource.find(fromKey);
			if (found == r.pairByResource.end())
				return Result::Ok;
			if (!sourced) {
				spdlog::error("DX12 buffer view refs: retarget to a buffer that cannot have views; the pair at slot {} stays with the old buffer", found->second);
				return Result::InvalidArgument;
			}
			if (r.pairByResource.contains(toKey)) {
				spdlog::error("DX12 buffer view refs: retarget to a buffer that already has a pair; the pair at slot {} stays with the old buffer", found->second);
				return Result::InvalidArgument;
			}
			const uint32_t slot = found->second;
			r.pairByResource.erase(found);
			Dx12WriteViewRefPair(impl, slot, source.resource, source.width, source.unordered, source.start);
			notes::NoteBufferViewRef({ r.heap, slot }, to);
			r.pairByResource.emplace(toKey, slot);
			return Result::Ok;
		}

		static bool Dx12HasViewRef(Dx12Device* impl, ResourceHandle handle) noexcept {
			if (!impl || !impl->viewRefs.ready || !handle.valid())
				return false;
			auto& r = impl->viewRefs;
			std::shared_lock read(r.lock);
			return r.pairByResource.contains(Dx12ViewRefKey(handle));
		}

		/**
		 * @brief A destroyed buffer's pair goes back to the client, null again. The deferred destruction has waited for the frames that
		 * read it.
		 */
		static void Dx12ReleaseViewRef(Dx12Device* impl, ResourceHandle handle) noexcept {
			if (!impl || !impl->viewRefs.ready || !handle.valid())
				return;
			auto& r = impl->viewRefs;
			const uint64_t key = Dx12ViewRefKey(handle);
			{
				std::shared_lock read(r.lock);
				if (!r.pairByResource.contains(key))
					return;
			}
			uint32_t slot = 0;
			BufferViewRefSlotSource source{};
			{
				std::unique_lock write(r.lock);
				const auto found = r.pairByResource.find(key);
				if (found == r.pairByResource.end())
					return;
				slot = found->second;
				r.pairByResource.erase(found);
				Dx12WriteViewRefPair(impl, slot, nullptr, 4, false);
				notes::NoteBufferViewRef({ r.heap, slot }, {});
				r.loggedFull = false;
				source = r.source;
			}
			source.releasePair(source.user, slot);
		}

		static Result d_createDescriptorHeap(Device* d, const DescriptorHeapDesc& hd, DescriptorHeapPtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);

			D3D12_DESCRIPTOR_HEAP_DESC desc{};
			desc.Type = ToDX(hd.type);
			desc.NumDescriptors = hd.capacity;
			desc.Flags = hd.shaderVisible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

			Microsoft::WRL::ComPtr<ID3D12DescriptorHeap> heap;
			const HRESULT created = impl->pNativeDevice->CreateDescriptorHeap(&desc, IID_PPV_ARGS(&heap));
			if (FAILED(created)) {
				RHI_FAIL(ToRHI(created));
			}

			const auto descriptorSize = impl->pNativeDevice->GetDescriptorHandleIncrementSize(desc.Type);
			Dx12DescriptorHeap H(heap, desc.Type, descriptorSize, (desc.Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) != 0, impl);
			// A shader-visible heap lives in video memory; a CPU-only heap in system memory.
			H.live = Dx12TrackLive(static_cast<uint32_t>(LiveMemorySite::DescriptorHeaps),
				static_cast<uint32_t>(H.shaderVisible ? LiveMemoryKind::DeviceLocal : LiveMemoryKind::System), uint64_t(desc.NumDescriptors) * descriptorSize);

			if (hd.shaderVisible && hd.type == DescriptorHeapType::CbvSrvUav)
				H.srvCopies = std::make_shared<Dx12SrvCopies>(hd.capacity, descriptorSize);

			Dx12TapHeapSlots(H, hd.capacity);
			const auto handle = impl->descHeaps.alloc(H);
			DescriptorHeap ret(handle);
			ret.vt = &g_dhvt;
			ret.impl = impl;
			out = MakeDescriptorHeapPtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}
		static void d_destroyDescriptorHeap(DeviceDeletionContext* d, DescriptorHeapHandle h) noexcept {
			auto* impl = dx12_detail::Dev(d);
			if (impl->viewRefs.ready) {
				std::unique_lock write(impl->viewRefs.lock);
				if (Dx12SameHeap(impl->viewRefs.heap, h))
					Dx12DropViewRefs(impl, "the pair heap was destroyed");
			}
			impl->descHeaps.free(h);
		}
		static bool DxGetDstCpu(Dx12Device* impl, DescriptorSlot s, D3D12_CPU_DESCRIPTOR_HANDLE& out, D3D12_DESCRIPTOR_HEAP_TYPE expect) {
			auto* H = impl->descHeaps.get(s.heap);
			if (!H || H->type != expect) return false;
			out = H->cpuStart;
			out.ptr += SIZE_T(s.index) * H->inc;
			return true;
		}

		static bool DxGetDstGpu(Dx12Device* impl, DescriptorSlot s,
			D3D12_GPU_DESCRIPTOR_HANDLE& out,
			D3D12_DESCRIPTOR_HEAP_TYPE expect) {
			auto* H = impl->descHeaps.get(s.heap);
			if (!H || H->type != expect || !H->shaderVisible) return false;
			out = H->gpuStart;
			out.ptr += static_cast<UINT64>(s.index) * H->inc;
			return true;
		}

		static D3D12_GPU_VIRTUAL_ADDRESS Dx12AccelerationStructureAddress(Dx12Device* impl, AccelerationStructureHandle handle) noexcept;
		static D3D12_GPU_VIRTUAL_ADDRESS Dx12BufferAddress(Dx12Device* impl, GpuBufferAddress address) noexcept;

		// A shader resource view cannot take a depth-stencil format (the device is removed: DXGI_ERROR_INVALID_CALL). A texture's depth
		// is read through the matching colour format of its depth plane, as Vulkan reads the view's depth aspect.
		static DXGI_FORMAT DxSrvFormat(DXGI_FORMAT format) noexcept {
			switch (format) {
			case DXGI_FORMAT_D24_UNORM_S8_UINT:
			case DXGI_FORMAT_R24G8_TYPELESS:
				return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
			case DXGI_FORMAT_D32_FLOAT:
				return DXGI_FORMAT_R32_FLOAT;
			case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
			case DXGI_FORMAT_R32G8X24_TYPELESS:
				return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
			case DXGI_FORMAT_D16_UNORM:
				return DXGI_FORMAT_R16_UNORM;
			default:
				return format;
			}
		}

		// A depth-stencil texture's stencil plane (SrvDesc plane 1): its stencil in the second channel. Unknown for other formats.
		static DXGI_FORMAT DxStencilSrvFormat(DXGI_FORMAT format) noexcept {
			switch (format) {
			case DXGI_FORMAT_D24_UNORM_S8_UINT:
			case DXGI_FORMAT_R24G8_TYPELESS:
			case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
				return DXGI_FORMAT_X24_TYPELESS_G8_UINT;
			case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
			case DXGI_FORMAT_R32G8X24_TYPELESS:
			case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
				return DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
			default:
				return DXGI_FORMAT_UNKNOWN;
			}
		}

		static Result d_createShaderResourceView(Device* d, DescriptorSlot s, const ResourceHandle& resource, const SrvDesc& dv) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);

			D3D12_CPU_DESCRIPTOR_HANDLE dst{};
			if (!DxGetDstCpu(impl, s, dst, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)) {
				BreakIfDebugging();
				return Result::InvalidArgument;
			}
			Dx12TapSlotView(impl, s, resource);
			Dx12SrvCopySlot copy{};
			if (const auto* heap = impl->descHeaps.get(s.heap); heap->srvCopies) {
				copy = { heap->srvCopies.get(), s.index, heap->srvCopies->Reserve(impl->pNativeDevice.Get(), s.index) };
				if (!copy.place.ptr) {
					spdlog::error("DX12 CreateShaderResourceView: no memory for the CPU copy of slot {}", s.index);
					return Result::OutOfMemory;
				}
			}

			D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Shader4ComponentMapping = (dv.componentMapping == 0)
				? D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
				: dv.componentMapping;

			// An acceleration structure is named by address, so its view never has a resource.
			if (!resource.valid() && dv.dimension != SrvDim::AccelerationStruct) {
				// A null view: reads return zero. D3D12 needs only its dimension and format.
				switch (dv.dimension) {
				case SrvDim::Buffer:
					desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
					desc.Format = dv.buffer.kind == BufferViewKind::Typed ? ToDxgi(dv.formatOverride)
						: (dv.buffer.kind == BufferViewKind::Raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN);
					if (dv.buffer.kind == BufferViewKind::Raw) desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
					if (dv.buffer.kind == BufferViewKind::Structured) desc.Buffer.StructureByteStride = (std::max)(dv.buffer.structureByteStride, 4u);
					break;
				case SrvDim::Texture1D: desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D; break;
				case SrvDim::Texture1DArray: desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY; break;
				case SrvDim::Texture2D: desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D; break;
				case SrvDim::Texture2DArray: desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; break;
				case SrvDim::Texture2DMS: desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS; break;
				case SrvDim::Texture2DMSArray: desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY; break;
				case SrvDim::Texture3D: desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; break;
				case SrvDim::TextureCube: desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; break;
				case SrvDim::TextureCubeArray: desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY; break;
				default:
					return Result::InvalidArgument;
				}
				if (dv.dimension != SrvDim::Buffer) {
					desc.Format = ToDxgi(dv.formatOverride);
					if (desc.Format == DXGI_FORMAT_UNKNOWN) return Result::InvalidArgument;
				}
				Dx12CreateSrv(impl, nullptr, &desc, dst, copy);
				return Result::Ok;
			}

			switch (dv.dimension) {
			case SrvDim::Buffer: {
				auto* B = impl->resources.get(resource);
				if (!B || !B->res) {
					BreakIfDebugging();
					return Result::InvalidArgument;
				}

				desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
				uint64_t first = 0;
				if (!Dx12PackedFirstElement(*B, dv.buffer.kind, dv.buffer.structureByteStride, dv.formatOverride, "SRV", first))
					return Result::InvalidArgument;
				switch (dv.buffer.kind) {
				case BufferViewKind::Raw:
					desc.Format = DXGI_FORMAT_R32_TYPELESS;
					desc.Buffer.FirstElement = static_cast<UINT>(dv.buffer.firstElement); // in 32-bit units
					desc.Buffer.NumElements = dv.buffer.numElements;
					desc.Buffer.StructureByteStride = 0;
					desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
					break;
				case BufferViewKind::Structured:
					desc.Format = DXGI_FORMAT_UNKNOWN;
					desc.Buffer.FirstElement = static_cast<UINT>(dv.buffer.firstElement);
					desc.Buffer.NumElements = dv.buffer.numElements;
					desc.Buffer.StructureByteStride = dv.buffer.structureByteStride;
					desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
					break;
				case BufferViewKind::Typed:
					desc.Format = ToDxgi(dv.formatOverride);
					desc.Buffer.FirstElement = static_cast<UINT>(dv.buffer.firstElement);
					desc.Buffer.NumElements = dv.buffer.numElements;
					desc.Buffer.StructureByteStride = 0;
					desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
					break;
				}
				desc.Buffer.FirstElement += first;
				Dx12CreateSrv(impl, B->res.Get(), &desc, dst, copy);
				return Result::Ok;
			}

			case SrvDim::Texture1D: {
				auto* T = impl->resources.get(resource); if (!T || !T->res) return Result::InvalidArgument;
				desc.Format = DxSrvFormat((dv.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(dv.formatOverride));
				desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
				desc.Texture1D.MostDetailedMip = dv.tex1D.mostDetailedMip;
				desc.Texture1D.MipLevels = dv.tex1D.mipLevels;
				desc.Texture1D.ResourceMinLODClamp = dv.tex1D.minLodClamp;
				Dx12CreateSrv(impl, T->res.Get(), &desc, dst, copy);
				return Result::Ok;
			}

			case SrvDim::Texture1DArray: {
				auto* T = impl->resources.get(resource); if (!T || !T->res) return Result::InvalidArgument;
				desc.Format = DxSrvFormat((dv.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(dv.formatOverride));
				desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY;
				desc.Texture1DArray.MostDetailedMip = dv.tex1DArray.mostDetailedMip;
				desc.Texture1DArray.MipLevels = dv.tex1DArray.mipLevels;
				desc.Texture1DArray.FirstArraySlice = dv.tex1DArray.firstArraySlice;
				desc.Texture1DArray.ArraySize = dv.tex1DArray.arraySize;
				desc.Texture1DArray.ResourceMinLODClamp = dv.tex1DArray.minLodClamp;
				auto* R = T->res.Get();
				Dx12CreateSrv(impl, R, &desc, dst, copy);
				return Result::Ok;
			}

			case SrvDim::Texture2D: {
				auto* T = impl->resources.get(resource); if (!T || !T->res) return Result::InvalidArgument;
				desc.Format = DxSrvFormat((dv.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(dv.formatOverride));
				if (dv.tex2D.planeSlice == 1 && DxStencilSrvFormat(T->fmt) != DXGI_FORMAT_UNKNOWN)
					desc.Format = DxStencilSrvFormat(T->fmt);
				desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				desc.Texture2D.MostDetailedMip = dv.tex2D.mostDetailedMip;
				desc.Texture2D.MipLevels = dv.tex2D.mipLevels;
				desc.Texture2D.PlaneSlice = dv.tex2D.planeSlice;
				desc.Texture2D.ResourceMinLODClamp = dv.tex2D.minLodClamp;
				Dx12CreateSrv(impl, T->res.Get(), &desc, dst, copy);
				return Result::Ok;
			}

			case SrvDim::Texture2DArray: {
				auto* T = impl->resources.get(resource); if (!T || !T->res) return Result::InvalidArgument;
				desc.Format = DxSrvFormat((dv.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(dv.formatOverride));
				desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
				desc.Texture2DArray.MostDetailedMip = dv.tex2DArray.mostDetailedMip;
				desc.Texture2DArray.MipLevels = dv.tex2DArray.mipLevels;
				desc.Texture2DArray.FirstArraySlice = dv.tex2DArray.firstArraySlice;
				desc.Texture2DArray.ArraySize = dv.tex2DArray.arraySize;
				desc.Texture2DArray.PlaneSlice = dv.tex2DArray.planeSlice;
				desc.Texture2DArray.ResourceMinLODClamp = dv.tex2DArray.minLodClamp;
				Dx12CreateSrv(impl, T->res.Get(), &desc, dst, copy);
				return Result::Ok;
			}

			case SrvDim::Texture2DMS: {
				auto* T = impl->resources.get(resource); if (!T || !T->res) return Result::InvalidArgument;
				desc.Format = DxSrvFormat((dv.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(dv.formatOverride));
				desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
				Dx12CreateSrv(impl, T->res.Get(), &desc, dst, copy);
				return Result::Ok;
			}

			case SrvDim::Texture2DMSArray: {
				auto* T = impl->resources.get(resource); if (!T || !T->res) return Result::InvalidArgument;
				desc.Format = DxSrvFormat((dv.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(dv.formatOverride));
				desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
				desc.Texture2DMSArray.FirstArraySlice = dv.tex2DMSArray.firstArraySlice;
				desc.Texture2DMSArray.ArraySize = dv.tex2DMSArray.arraySize;
				Dx12CreateSrv(impl, T->res.Get(), &desc, dst, copy);
				return Result::Ok;
			}

			case SrvDim::Texture3D: {
				auto* T = impl->resources.get(resource); if (!T || !T->res) return Result::InvalidArgument;
				desc.Format = DxSrvFormat((dv.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(dv.formatOverride));
				desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
				desc.Texture3D.MostDetailedMip = dv.tex3D.mostDetailedMip;
				desc.Texture3D.MipLevels = dv.tex3D.mipLevels;
				desc.Texture3D.ResourceMinLODClamp = dv.tex3D.minLodClamp;
				Dx12CreateSrv(impl, T->res.Get(), &desc, dst, copy);
				return Result::Ok;
			}

			case SrvDim::TextureCube: {
				auto* T = impl->resources.get(resource); if (!T || !T->res) return Result::InvalidArgument;
				desc.Format = DxSrvFormat((dv.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(dv.formatOverride));
				desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
				desc.TextureCube.MostDetailedMip = dv.cube.mostDetailedMip;
				desc.TextureCube.MipLevels = dv.cube.mipLevels;
				desc.TextureCube.ResourceMinLODClamp = dv.cube.minLodClamp;
				Dx12CreateSrv(impl, T->res.Get(), &desc, dst, copy);
				return Result::Ok;
			}

			case SrvDim::TextureCubeArray: {
				auto* T = impl->resources.get(resource); if (!T || !T->res) return Result::InvalidArgument;
				desc.Format = DxSrvFormat((dv.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(dv.formatOverride));
				desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY;
				desc.TextureCubeArray.MostDetailedMip = dv.cubeArray.mostDetailedMip;
				desc.TextureCubeArray.MipLevels = dv.cubeArray.mipLevels;
				desc.TextureCubeArray.First2DArrayFace = dv.cubeArray.first2DArrayFace;
				desc.TextureCubeArray.NumCubes = dv.cubeArray.numCubes;
				desc.TextureCubeArray.ResourceMinLODClamp = dv.cubeArray.minLodClamp;
				Dx12CreateSrv(impl, T->res.Get(), &desc, dst, copy);
				return Result::Ok;
			}

			case SrvDim::AccelerationStruct: {
				(void)resource;
				D3D12_GPU_VIRTUAL_ADDRESS address = dv.accel.deviceAddress;
				if (address == 0 && dv.accel.address.buffer.valid()) {
					address = Dx12BufferAddress(impl, dv.accel.address);
				}
				if (address == 0) {
					address = Dx12AccelerationStructureAddress(impl, dv.accel.accelerationStructure);
				}
				if (address == 0) return Result::InvalidArgument;
				desc.Format = DXGI_FORMAT_UNKNOWN;
				desc.ViewDimension = D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
				desc.RaytracingAccelerationStructure.Location = address;
				Dx12CreateSrv(impl, nullptr, &desc, dst, copy);
				return Result::Ok;
			}

			default: break;
			}
			BreakIfDebugging();
			return Result::InvalidArgument;
		}

		/**
		 * @brief Copies views from the heap's CPU copies, since D3D12 cannot read a shader-visible heap. The destination slots have no
		 * copy of their own.
		 */
		static Result d_copyShaderResourceViews(Device* d, DescriptorSlot first, Span<uint32_t> sources) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			auto* heap = impl ? impl->descHeaps.get(first.heap) : nullptr;
			if (!heap || !heap->srvCopies) return Result::Unsupported;
			if (sources.size == 0) return Result::Ok;
			if (uint64_t(first.index) + sources.size > heap->capacity) {
				spdlog::error("DX12 CopyShaderResourceViews: slots {} to {} are past the heap's {}", first.index, uint64_t(first.index) + sources.size - 1, heap->capacity);
				return Result::InvalidArgument;
			}
			constexpr uint32_t kBatch = 128;
			for (uint32_t i = 0; i < sources.size; ++i)
				if (!heap->srvCopies->Find(sources.data[i]).ptr) {
					spdlog::error("DX12 CopyShaderResourceViews: slot {} holds no shader resource view (source {} of {})", sources.data[i], i, sources.size);
					return Result::InvalidArgument;
				}
			for (uint32_t at = 0; at < sources.size; at += kBatch) {
				const uint32_t count = (std::min)(kBatch, sources.size - at);
				D3D12_CPU_DESCRIPTOR_HANDLE from[kBatch];
				for (uint32_t i = 0; i < count; ++i)
					from[i] = heap->srvCopies->Find(sources.data[at + i]);
				const D3D12_CPU_DESCRIPTOR_HANDLE to{ heap->cpuStart.ptr + SIZE_T(first.index + at) * heap->inc };
				// Null source sizes mean one descriptor each.
				impl->pNativeDevice->CopyDescriptors(1, &to, &count, count, from, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			}
			Dx12CaptureCopiedSlots(impl, *heap, first.index, sources);
			return Result::Ok;
		}

		static Result d_createUnorderedAccessView(Device* d, DescriptorSlot s, const ResourceHandle& resource, const UavDesc& dv) noexcept
		{
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				BreakIfDebugging();
				return Result::Failed;
			};

			D3D12_CPU_DESCRIPTOR_HANDLE dst{};
			if (!DxGetDstCpu(impl, s, dst, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)) {
				BreakIfDebugging();
				return Result::InvalidArgument;
			}
			Dx12TapSlotView(impl, s, resource);

			D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
			ID3D12Resource* pResource = nullptr;
			ID3D12Resource* pCounterResource = nullptr; // optional, for structured append/consume
			auto* nativeResource = impl->resources.get(resource);
			if (!nativeResource || !nativeResource->res) {
				BreakIfDebugging();
				return Result::InvalidArgument;
			}
			const auto nativeDesc = nativeResource->res->GetDesc();
			const D3D12_RESOURCE_FLAGS askedFlags = nativeResource->packed ? nativeResource->packedFlags : nativeDesc.Flags;
			if ((askedFlags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
				spdlog::error(
					"DX12 CreateUnorderedAccessView rejected resource without ALLOW_UNORDERED_ACCESS: handle=({}, {}) dimension={} nativeFlags=0x{:X}",
					resource.index, resource.generation, static_cast<uint32_t>(dv.dimension),
					static_cast<uint32_t>(askedFlags));
				return Result::InvalidArgument;
			}

			switch (dv.dimension)
			{
				// ========================= Buffer UAV =========================
			case UavDim::Buffer:
			{
				auto* B = impl->resources.get(resource);
				if (!B || !B->res) {
					BreakIfDebugging();
					return Result::InvalidArgument;
				}

				uint64_t first = 0;
				if (!Dx12PackedFirstElement(*B, dv.buffer.kind, dv.buffer.structureByteStride, dv.formatOverride, "UAV", first))
					return Result::InvalidArgument;
				if (B->packed && dv.buffer.counterOffsetInBytes != 0) {
					spdlog::error("DX12 CreateUnorderedAccessView: buffer '{}' is packed and cannot hold a UAV counter; make it with RF_OwnResource",
						Dx12BufferName(*B));
					return Result::InvalidArgument;
				}
				pResource = B->res.Get();
				desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
				desc.Buffer.FirstElement = dv.buffer.firstElement + first;
				desc.Buffer.NumElements = dv.buffer.numElements;
				desc.Buffer.CounterOffsetInBytes = (UINT)dv.buffer.counterOffsetInBytes;

				switch (dv.buffer.kind)
				{
				case BufferViewKind::Raw:
					desc.Format = DXGI_FORMAT_R32_TYPELESS;
					desc.Buffer.StructureByteStride = 0;
					desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
					break;

				case BufferViewKind::Structured:
					desc.Format = DXGI_FORMAT_UNKNOWN;
					desc.Buffer.StructureByteStride = dv.buffer.structureByteStride;
					desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
					// If caller provided a counter offset, assume the counter is in the same buffer.
					if (dv.buffer.counterOffsetInBytes != 0)
						pCounterResource = pResource;
					break;

				case BufferViewKind::Typed:
					desc.Format = ToDxgi(dv.formatOverride);
					desc.Buffer.StructureByteStride = 0;
					desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
					break;
				}

				Dx12CreateUav(impl, pResource, pCounterResource, &desc, dst);
				return Result::Ok;
			}

			// ========================= Texture UAVs =========================
			case UavDim::Texture1D:
			{
				auto* T = impl->resources.get(resource);
				if (!T || !T->res) {
					BreakIfDebugging();
					return Result::InvalidArgument;
				}
				pResource = T->res.Get();
				if (dv.formatOverride != Format::Unknown) {
					desc.Format = ToDxgi(dv.formatOverride);
				}
				else {
					desc.Format = T->fmt;
				}
				desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
				desc.Texture1D.MipSlice = dv.texture1D.mipSlice;

				Dx12CreateUav(impl, pResource, nullptr, &desc, dst);
				return Result::Ok;
			}

			case UavDim::Texture1DArray:
			{
				auto* T = impl->resources.get(resource);
				if (!T || !T->res) {
					BreakIfDebugging();
					return Result::InvalidArgument;
				}
				pResource = T->res.Get();

				if (dv.formatOverride != Format::Unknown) {
					desc.Format = ToDxgi(dv.formatOverride);
				}
				else {
					desc.Format = T->fmt;
				}
				desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
				desc.Texture1DArray.MipSlice = dv.texture1DArray.mipSlice;
				desc.Texture1DArray.FirstArraySlice = dv.texture1DArray.firstArraySlice;
				desc.Texture1DArray.ArraySize = dv.texture1DArray.arraySize;

				Dx12CreateUav(impl, pResource, nullptr, &desc, dst);
				return Result::Ok;
			}

			case UavDim::Texture2D:
			{
				auto* T = impl->resources.get(resource);
				if (!T || !T->res) {
					BreakIfDebugging();
					return Result::InvalidArgument;
				}
				pResource = T->res.Get();

				if (dv.formatOverride != Format::Unknown) {
					desc.Format = ToDxgi(dv.formatOverride);
				}
				else {
					desc.Format = T->fmt;
				}			desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
				desc.Texture2D.MipSlice = dv.texture2D.mipSlice;
				desc.Texture2D.PlaneSlice = dv.texture2D.planeSlice;

				Dx12CreateUav(impl, pResource, nullptr, &desc, dst);
				return Result::Ok;
			}

			case UavDim::Texture2DArray:
			{
				auto* T = impl->resources.get(resource);
				if (!T || !T->res) {
					BreakIfDebugging();
					return Result::InvalidArgument;
				}
				pResource = T->res.Get();

				if (dv.formatOverride != Format::Unknown) {
					desc.Format = ToDxgi(dv.formatOverride);
				}
				else {
					desc.Format = T->fmt;
				}			desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
				desc.Texture2DArray.MipSlice = dv.texture2DArray.mipSlice;
				desc.Texture2DArray.FirstArraySlice = dv.texture2DArray.firstArraySlice;
				desc.Texture2DArray.ArraySize = dv.texture2DArray.arraySize;
				desc.Texture2DArray.PlaneSlice = dv.texture2DArray.planeSlice;

				Dx12CreateUav(impl, pResource, nullptr, &desc, dst);
				return Result::Ok;
			}

			case UavDim::Texture3D:
			{
				auto* T = impl->resources.get(resource);
				if (!T || !T->res) {
					BreakIfDebugging();
					return Result::InvalidArgument;
				}
				pResource = T->res.Get();

				if (dv.formatOverride != Format::Unknown) {
					desc.Format = ToDxgi(dv.formatOverride);
				}
				else {
					desc.Format = T->fmt;
				}			desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
				desc.Texture3D.MipSlice = dv.texture3D.mipSlice;
				desc.Texture3D.FirstWSlice = dv.texture3D.firstWSlice;
				desc.Texture3D.WSize = (dv.texture3D.wSize == 0) ? UINT(-1) : dv.texture3D.wSize;

				Dx12CreateUav(impl, pResource, nullptr, &desc, dst);
				return Result::Ok;
			}

			case UavDim::Texture2DMS:
			case UavDim::Texture2DMSArray:
				// UAVs for MSAA textures are not supported by D3D12
				BreakIfDebugging();
				return Result::Unsupported;
			}
			BreakIfDebugging();
			return Result::InvalidArgument;
		}

		static Result d_createConstantBufferView(Device* d, DescriptorSlot s, const ResourceHandle& bh, const CbvDesc& dv) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			D3D12_CPU_DESCRIPTOR_HANDLE dst{};
			if (!DxGetDstCpu(impl, s, dst, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)) return Result::InvalidArgument;
			auto* B = impl->resources.get(bh); if (!B) {
				BreakIfDebugging();
				return Result::InvalidArgument;
			}

			D3D12_CONSTANT_BUFFER_VIEW_DESC desc{};
			desc.BufferLocation = B->BufferAddress() + dv.byteOffset;
			desc.SizeInBytes = (UINT)((dv.byteSize + 255) & ~255u);
			impl->pNativeDevice->CreateConstantBufferView(&desc, dst);
			Dx12NoteSlot(impl, dst, rhi::dx12::DescriptorSlotKind::Cbv, B->res.Get(), &desc, sizeof(desc));
			Dx12TapSlotSet(impl, s, bh, dv.byteOffset, desc.SizeInBytes);
			return Result::Ok;
		}

		static Result d_createSampler(Device* d, DescriptorSlot s, const SamplerDesc& sd) noexcept
		{
			auto* impl = static_cast<Dx12Device*>(d->impl);
			D3D12_CPU_DESCRIPTOR_HANDLE dst{};
			if (!DxGetDstCpu(impl, s, dst, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER)) {
				BreakIfDebugging();
				return Result::InvalidArgument;
			}

			D3D12_SAMPLER_DESC desc{};
			desc.Filter = BuildDxFilter(sd);
			desc.AddressU = ToDX(sd.addressU);
			desc.AddressV = ToDX(sd.addressV);
			desc.AddressW = ToDX(sd.addressW);

			// DX12 ignores unnormalizedCoordinates (always normalized)

			// Clamp anisotropy to device limit (DX12 spec says 1->16)
			desc.MaxAnisotropy = (sd.maxAnisotropy > 1) ? (std::min<uint32_t>(sd.maxAnisotropy, 16u)) : 1u;

			desc.MipLODBias = sd.mipLodBias;
			desc.MinLOD = EffectiveDxMinLod(sd);
			desc.MaxLOD = EffectiveDxMaxLod(sd);

			desc.ComparisonFunc = sd.compareEnable ? ToDX(sd.compareOp) : D3D12_COMPARISON_FUNC_NEVER;

			FillDxBorderColor(sd, desc.BorderColor);

			impl->pNativeDevice->CreateSampler(&desc, dst);
			Dx12NoteSlot(impl, dst, rhi::dx12::DescriptorSlotKind::Sampler, nullptr, &desc, sizeof(desc));
			return Result::Ok;
		}

		static Result d_createRenderTargetView(Device* d, DescriptorSlot s, const ResourceHandle& texture, const RtvDesc& rd) noexcept
		{
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				BreakIfDebugging();
				return Result::Failed;
			}

			D3D12_CPU_DESCRIPTOR_HANDLE dst{};
			if (!DxGetDstCpu(impl, s, dst, D3D12_DESCRIPTOR_HEAP_TYPE_RTV)) {
				BreakIfDebugging();
				return Result::InvalidArgument;
			}

			// For texture RTVs we expect a texture resource
			auto* T = impl->resources.get(texture);
			if (!T && rd.dimension != RtvDim::Buffer) {
				BreakIfDebugging();
				return Result::InvalidArgument;
			}
			if (rd.dimension != RtvDim::Buffer && (!T || !T->res)) {
				spdlog::critical(
					"DX12 createRTV: null resource for handle=({}, {}) heap=({}, {}) fmt={} dim={} tex={}x{}",
					texture.index,
					texture.generation,
					s.heap.index,
					s.index,
					T ? static_cast<unsigned>(T->fmt) : 0u,
					T ? static_cast<unsigned>(T->dim) : 0u,
					T ? T->tex.w : 0u,
					T ? T->tex.h : 0u);
				BreakIfDebugging();
				return Result::InvalidArgument;
			}

			D3D12_RENDER_TARGET_VIEW_DESC r{};
			ID3D12Resource* pRes = nullptr;

			switch (rd.dimension)
			{
			case RtvDim::Texture1D:
			{
				pRes = T->res.Get();
				r.Format = (rd.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(rd.formatOverride);
				r.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1D;
				r.Texture1D.MipSlice = rd.range.baseMip;
				break;
			}

			case RtvDim::Texture1DArray:
			{
				pRes = T->res.Get();
				r.Format = (rd.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(rd.formatOverride);
				r.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE1DARRAY;
				r.Texture1DArray.MipSlice = rd.range.baseMip;
				r.Texture1DArray.FirstArraySlice = rd.range.baseLayer;
				r.Texture1DArray.ArraySize = rd.range.layerCount;
				break;
			}

			case RtvDim::Texture2D:
			{
				pRes = T->res.Get();
				r.Format = (rd.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(rd.formatOverride);
				r.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
				r.Texture2D.MipSlice = rd.range.baseMip;
				r.Texture2D.PlaneSlice = 0; // no plane in desc -> default to 0
				break;
			}

			case RtvDim::Texture2DArray:
			{
				pRes = T->res.Get();
				r.Format = (rd.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(rd.formatOverride);
				r.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
				r.Texture2DArray.MipSlice = rd.range.baseMip;
				r.Texture2DArray.FirstArraySlice = rd.range.baseLayer;
				r.Texture2DArray.ArraySize = rd.range.layerCount;
				r.Texture2DArray.PlaneSlice = 0;
				break;
			}

			case RtvDim::Texture2DMS:
			{
				pRes = T->res.Get();
				r.Format = (rd.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(rd.formatOverride);
				r.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMS;
				break;
			}

			case RtvDim::Texture2DMSArray:
			{
				pRes = T->res.Get();
				r.Format = (rd.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(rd.formatOverride);
				r.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
				r.Texture2DMSArray.FirstArraySlice = rd.range.baseLayer;
				r.Texture2DMSArray.ArraySize = rd.range.layerCount;
				break;
			}

			case RtvDim::Texture3D:
			{
				pRes = T->res.Get();
				r.Format = (rd.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(rd.formatOverride);
				r.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
				r.Texture3D.MipSlice = rd.range.baseMip;
				// Reuse range.baseLayer/layerCount to address Z-slices of the 3D subresource.
				r.Texture3D.FirstWSlice = rd.range.baseLayer;
				r.Texture3D.WSize = (rd.range.layerCount == 0) ? UINT(-1) : rd.range.layerCount;
				break;
			}

			case RtvDim::Buffer:
			{
				// TODO: What is this?
				BreakIfDebugging();
				return Result::Unsupported;
			}

			default:
				BreakIfDebugging();
				return Result::Unsupported;
			}
			impl->pNativeDevice->CreateRenderTargetView(pRes, &r, dst);
			if (const auto* heap = impl->descHeaps.get(s.heap); heap->rtvSlices && s.index < heap->rtvSlices->size()) {
				const bool array = rd.dimension == RtvDim::Texture1DArray || rd.dimension == RtvDim::Texture2DArray || rd.dimension == RtvDim::Texture2DMSArray;
				(*heap->rtvSlices)[s.index] = array ? Dx12RtvSlices{ rd.range.baseLayer, rd.range.layerCount } : Dx12RtvSlices{};
			}
			Dx12KeptNoteSlot(dst.ptr, pRes, "render target view");
			Dx12CaptureSlot(impl, dst, rhi::dx12::DescriptorSlotKind::Rtv, pRes, &r, sizeof(r));
			return Result::Ok;
		}

		static Result d_createDepthStencilView(Device* d, DescriptorSlot s, const ResourceHandle& texture, const DsvDesc& dd) noexcept
		{
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				BreakIfDebugging();
				return Result::Failed;
			}

			D3D12_CPU_DESCRIPTOR_HANDLE dst{};
			if (!DxGetDstCpu(impl, s, dst, D3D12_DESCRIPTOR_HEAP_TYPE_DSV)) {
				BreakIfDebugging();
				return Result::InvalidArgument;
			}

			auto* T = impl->resources.get(texture);
			if (!T) {
				BreakIfDebugging();
				return Result::InvalidArgument;
			}

			D3D12_DEPTH_STENCIL_VIEW_DESC z{};
			z.Format = (dd.formatOverride == Format::Unknown) ? T->fmt : ToDxgi(dd.formatOverride);
			z.Flags = (dd.readOnlyDepth ? D3D12_DSV_FLAG_READ_ONLY_DEPTH : (D3D12_DSV_FLAGS)0) |
				(dd.readOnlyStencil ? D3D12_DSV_FLAG_READ_ONLY_STENCIL : (D3D12_DSV_FLAGS)0);

			switch (dd.dimension)
			{
			case DsvDim::Texture1D:
				z.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1D;
				z.Texture1D.MipSlice = dd.range.baseMip;
				break;

			case DsvDim::Texture1DArray:
				z.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE1DARRAY;
				z.Texture1DArray.MipSlice = dd.range.baseMip;
				z.Texture1DArray.FirstArraySlice = dd.range.baseLayer;
				z.Texture1DArray.ArraySize = dd.range.layerCount;
				break;

			case DsvDim::Texture2D:
				z.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
				z.Texture2D.MipSlice = dd.range.baseMip;
				break;

			case DsvDim::Texture2DArray:
				z.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
				z.Texture2DArray.MipSlice = dd.range.baseMip;
				z.Texture2DArray.FirstArraySlice = dd.range.baseLayer;
				z.Texture2DArray.ArraySize = dd.range.layerCount;
				break;

			case DsvDim::Texture2DMS:
				z.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMS;
				break;

			case DsvDim::Texture2DMSArray:
				z.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
				z.Texture2DMSArray.FirstArraySlice = dd.range.baseLayer;
				z.Texture2DMSArray.ArraySize = dd.range.layerCount;
				break;

			default:
				BreakIfDebugging();
				return Result::Unsupported;
			}

			impl->pNativeDevice->CreateDepthStencilView(T->res.Get(), &z, dst);
			Dx12KeptNoteSlot(dst.ptr, T->res.Get(), "depth stencil view");
			Dx12CaptureSlot(impl, dst, rhi::dx12::DescriptorSlotKind::Dsv, T->res.Get(), &z, sizeof(z));
			return Result::Ok;
		}

		static Result d_createCommandAllocator(Device* d, QueueKind q, CommandAllocatorPtr& out) noexcept;
		// D3D12 allocators are per command list type, which every queue of a kind shares.
		static Result d_createCommandAllocatorForQueue(Device* d, const Queue& q, CommandAllocatorPtr& out) noexcept { return d_createCommandAllocator(d, q.GetKind(), out); }
		static Result d_createCommandAllocator(Device* d, QueueKind q, CommandAllocatorPtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			ID3D12Device* createDevice = impl->steamlineInitialized ? impl->pSLProxyDevice.Get() : impl->pNativeDevice.Get();
			Microsoft::WRL::ComPtr<ID3D12CommandAllocator> createdAllocator;
			if (const auto hr = createDevice->CreateCommandAllocator(ToDX(q), IID_PPV_ARGS(&createdAllocator)); FAILED(hr)) {
				spdlog::error("DX12 create command allocator failed queue={} hr=0x{:08X}", static_cast<int>(q), static_cast<unsigned>(hr));
				BreakIfDebugging();
				return ToRHI(hr);
			}

			Microsoft::WRL::ComPtr<ID3D12CommandAllocator> nativeAllocator = createdAllocator;
			Microsoft::WRL::ComPtr<ID3D12CommandAllocator> proxyAllocator;
			if (impl->steamlineInitialized) {
#if BASICRHI_ENABLE_STREAMLINE
				proxyAllocator = createdAllocator;
				ID3D12CommandAllocator* extractedAllocator = nullptr;
				if (SL_FAILED(res, g_dx12Streamline.getNativeInterface(proxyAllocator.Get(), reinterpret_cast<void**>(&extractedAllocator))) || !extractedAllocator) {
					spdlog::error("DX12 Streamline failed to expose the native command allocator for queue={}", static_cast<int>(q));
					return Result::Failed;
				}
				nativeAllocator.Attach(extractedAllocator);
#else
				return Result::Unsupported;
#endif
			}

			Dx12Allocator A(nativeAllocator, ToDX(q), impl, proxyAllocator);
			const auto h = impl->allocators.alloc(A);

			CommandAllocator ret{ h };
			ret.impl = impl;
			ret.backendState = impl->allocators.get(h);
			ret.vt = &g_calvt;
			out = MakeCommandAllocatorPtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}

		static void d_destroyCommandAllocator(DeviceDeletionContext* d, CommandAllocator* ca) noexcept {
			dx12_detail::Dev(d)->allocators.free(ca->GetHandle());
		}

		static Result d_createCommandList(Device* d, QueueKind q, CommandAllocator ca, CommandListPtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			ID3D12Device* createDevice = impl->steamlineInitialized ? impl->pSLProxyDevice.Get() : impl->pNativeDevice.Get();
			const auto* A = dx12_detail::Alloc(&ca);
			if (!A) {
				RHI_FAIL(Result::InvalidArgument);
			}

			ID3D12CommandAllocator* creationAllocator = impl->steamlineInitialized && A->slProxyAlloc
				? A->slProxyAlloc.Get()
				: A->alloc.Get();
			ComPtr<ID3D12GraphicsCommandList> createdCl;
			if (const auto hr = createDevice->CreateCommandList(0, A->type, creationAllocator, nullptr, IID_PPV_ARGS(&createdCl)); FAILED(hr)) {
				spdlog::error("DX12 create command list CreateCommandList failed queue={} hr=0x{:08X}", static_cast<int>(q), static_cast<unsigned>(hr));
				RHI_FAIL(ToRHI(hr));
			}

			ComPtr<ID3D12GraphicsCommandList> nativeCl0 = createdCl;
			ComPtr<ID3D12GraphicsCommandList> proxyCl;
			if (impl->steamlineInitialized) {
#if BASICRHI_ENABLE_STREAMLINE
				proxyCl = createdCl;
				ID3D12GraphicsCommandList* extractedCl = nullptr;
				if (SL_FAILED(res, g_dx12Streamline.getNativeInterface(proxyCl.Get(), reinterpret_cast<void**>(&extractedCl))) || !extractedCl) {
					spdlog::error("DX12 Streamline failed to expose the native command list for queue={}", static_cast<int>(q));
					return Result::Failed;
				}
				nativeCl0.Attach(extractedCl);
#else
				return Result::Unsupported;
#endif
			}

			// Attempt upcast to ID3D12GraphicsCommandList10
			Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList10> cl;
			if (const auto hr = nativeCl0.As(&cl); FAILED(hr)) {
				spdlog::error("DX12 create command list As(ID3D12GraphicsCommandList10) failed queue={} hr=0x{:08X}", static_cast<int>(q), static_cast<unsigned>(hr));
				RHI_FAIL(ToRHI(hr));
			}
			
			Dx12CommandList rec(cl, A->alloc, A->type, impl);
			rec.recordedFrom = ca.GetHandle();
			rec.slProxyCl = proxyCl;
			if (impl->pNativeDeviceRaytracing2) {
				(void)cl.As(&rec.clRaytracing2);
			}
			Dx12CommandList recWithScratch = rec;
			if (!Dx12EnsureRootCbvScratchPage(impl, recWithScratch, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)) {
				spdlog::error("DX12 create command list EnsureRootCbvScratchPage failed queue={}", static_cast<int>(q));
				RHI_FAIL(Result::Failed);
			}
			recWithScratch.open = true;  // CreateCommandList opens it
			Dx12TapReset(recWithScratch);
			const auto h = impl->commandLists.alloc(recWithScratch);
			const_cast<Dx12Allocator*>(A)->lists.push_back(h);
			if (Dx12CommandList* owner = impl->commandLists.get(h)) {
				(void)cl->SetPrivateData(kDx12ListOwnerGuid, sizeof(owner), &owner);
			}

			CommandList ret{ h };
			ret.impl = impl;
			ret.backendState = impl->commandLists.get(h);
			ret.vt = &g_clvt;
			out = MakeCommandListPtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}

		// A bundle, from the allocator's bundle allocator (made here with its first secondary: an allocator is recorded from by
		// one thread at a time). Created closed: Recycle, then BeginSecondary.
		static Result d_createSecondaryCommandList(Device* d, QueueKind q, CommandAllocator ca, CommandListPtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			auto* A = dx12_detail::Alloc(&ca);
			if (!impl || !impl->pNativeDevice || !A || A->type != D3D12_COMMAND_LIST_TYPE_DIRECT) {
				out.Reset();
				RHI_FAIL(Result::InvalidArgument);
			}
			if (!A->bundleAlloc) {
				if (const auto hr = impl->pNativeDevice->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&A->bundleAlloc)); FAILED(hr)) {
					spdlog::error("DX12 create bundle allocator failed hr=0x{:08X}", static_cast<unsigned>(hr));
					out.Reset();
					RHI_FAIL(ToRHI(hr));
				}
			}
			ComPtr<ID3D12GraphicsCommandList> created;
			if (const auto hr = impl->pNativeDevice->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, A->bundleAlloc.Get(), nullptr, IID_PPV_ARGS(&created)); FAILED(hr)) {
				spdlog::error("DX12 create bundle failed queue={} hr=0x{:08X}", static_cast<int>(q), static_cast<unsigned>(hr));
				out.Reset();
				RHI_FAIL(ToRHI(hr));
			}
			Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList10> cl;
			if (const auto hr = created.As(&cl); FAILED(hr)) {
				spdlog::error("DX12 create bundle As(ID3D12GraphicsCommandList10) failed hr=0x{:08X}", static_cast<unsigned>(hr));
				out.Reset();
				RHI_FAIL(ToRHI(hr));
			}
			if (const auto hr = cl->Close(); FAILED(hr)) {
				out.Reset();
				RHI_FAIL(ToRHI(hr));
			}

			Dx12CommandList rec(cl, A->bundleAlloc, D3D12_COMMAND_LIST_TYPE_BUNDLE, impl);
			rec.recordedFrom = ca.GetHandle();
			rec.bundle = true;
			if (!Dx12EnsureRootCbvScratchPage(impl, rec, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT)) {
				spdlog::error("DX12 create bundle EnsureRootCbvScratchPage failed");
				out.Reset();
				RHI_FAIL(Result::Failed);
			}
			const auto h = impl->commandLists.alloc(rec);
			A->lists.push_back(h);
			CommandList ret{ h };
			ret.impl = impl;
			ret.backendState = impl->commandLists.get(h);
			ret.vt = &g_clvt;
			out = MakeCommandListPtr(d, ret, impl->selfWeak.lock());
			return Result::Ok;
		}

		static Result d_createCommittedBuffer(Device* d, const ResourceDesc& bd, ResourcePtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl || !impl->pNativeDevice || bd.buffer.sizeBytes == 0) {
				RHI_FAIL(Result::InvalidArgument);
			}

			const D3D12_HEAP_PROPERTIES hp = ToDxHeapProperties(bd.heapType);

			const auto hf = ToDX(bd.heapFlags);

			const D3D12_RESOURCE_FLAGS flags = ToDX(bd.resourceFlags);
			const D3D12_RESOURCE_DESC1  desc = MakeBufferDesc1(bd.buffer.sizeBytes, flags);

			Microsoft::WRL::ComPtr<ID3D12Resource> res;
			// Buffers must use UNDEFINED layout per spec
			constexpr D3D12_BARRIER_LAYOUT initialLayout = D3D12_BARRIER_LAYOUT_UNDEFINED;

			std::vector<DXGI_FORMAT> castableFormats;
			for (const auto& fmt : bd.castableFormats) {
				castableFormats.push_back(ToDxgi(fmt));
			}

			ZoneScopedN("RHI.DX12.CreateCommitted");
			ZoneValue(bd.buffer.sizeBytes);
			const HRESULT hr = Dx12AllocateWithRetry(impl, [&] { return impl->pNativeDevice->CreateCommittedResource3(
				&hp,
				hf,
				&desc,
				initialLayout,
				/*pOptimizedClearValue*/ nullptr,        // buffers: must be null
				/*pProtectedSession*/   nullptr,
				/*NumCastableFormats*/   static_cast<uint32_t>(castableFormats.size()),
				/*pCastableFormats*/     castableFormats.data(),
				IID_PPV_ARGS(&res)); });
			if (FAILED(hr)) {
				RHI_FAIL(ToRHI(hr));
			}

			if (bd.debugName) {
				res->SetName(std::wstring(bd.debugName, bd.debugName + ::strlen(bd.debugName)).c_str());
			}

			Dx12Resource B(std::move(res), bd.buffer.sizeBytes, impl);
			B.committedBytes = Dx12AllocationBytes(impl->pNativeDevice.Get(), desc, castableFormats);
			if (bd.debugName) B.committedName = bd.debugName;
			B.live = Dx12TrackLive(static_cast<uint32_t>(LiveMemorySite::Buffers), Dx12LiveKind(hp), B.committedBytes);
			Dx12NoteMemoryEvent("alloc", "Buffer", B.committedBytes, bd.debugName);
			const auto handle = impl->resources.alloc(B);

			Resource ret{ handle, false };
			ret.impl = impl;
			ret.vt = &g_buf_rvt;
			out = MakeBufferPtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}

		static Result d_createCommittedTexture(Device* d, const ResourceDesc& td, ResourcePtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl || !impl->pNativeDevice || td.texture.width == 0 || td.texture.height == 0 || td.texture.format == Format::Unknown) {
				RHI_FAIL(Result::InvalidArgument);
			}

			const D3D12_HEAP_PROPERTIES hp = ToDxHeapProperties(td.heapType);

			const auto hf = ToDX(td.heapFlags);

			const D3D12_RESOURCE_DESC1 desc = MakeTexDesc1(td);

			D3D12_CLEAR_VALUE* pClear = nullptr;
			D3D12_CLEAR_VALUE clear;
			if (td.texture.optimizedClear) {
				clear = ToDX(*td.texture.optimizedClear);
				pClear = &clear;
			}
			// Textures can specify InitialLayout (enhanced barriers)
			const D3D12_BARRIER_LAYOUT initialLayout = ToDX(td.texture.initialLayout);

			std::vector<DXGI_FORMAT> castableFormats;
			for (const auto& fmt : td.castableFormats) {
				castableFormats.push_back(ToDxgi(fmt));
			}

			ZoneScopedN("RHI.DX12.CreateCommitted");
			Microsoft::WRL::ComPtr<ID3D12Resource> res;
			HRESULT hr = Dx12AllocateWithRetry(impl, [&] { return impl->pNativeDevice->CreateCommittedResource3(
				&hp,
				hf,
				&desc,
				initialLayout,
				pClear,
				/*pProtectedSession*/ nullptr,
				/*NumCastableFormats*/ static_cast<uint32_t>(castableFormats.size()),
				/*pCastableFormats*/   castableFormats.data(),
				IID_PPV_ARGS(&res)); });
			if (FAILED(hr)) {
				spdlog::error("Failed to create committed texture: {0}", hr);
				RHI_FAIL(ToRHI(hr));
			};

			if (td.debugName) res->SetName(std::wstring(td.debugName, td.debugName + ::strlen(td.debugName)).c_str());
			Dx12CaptureTexture(impl, res.Get(), initialLayout, castableFormats);

			const auto arraySize = td.type == ResourceType::Texture3D ? 1 : td.texture.depthOrLayers;
			const auto depth = td.type == ResourceType::Texture3D ? td.texture.depthOrLayers : 1;
			Dx12Resource T(std::move(res), desc.Format, td.texture.width, td.texture.height,
				td.texture.mipLevels, arraySize, (td.type == ResourceType::Texture3D)
				? D3D12_RESOURCE_DIMENSION_TEXTURE3D
				: (td.type == ResourceType::Texture2D ? D3D12_RESOURCE_DIMENSION_TEXTURE2D
					: D3D12_RESOURCE_DIMENSION_TEXTURE1D), depth, impl);
			T.committedBytes = Dx12AllocationBytes(impl->pNativeDevice.Get(), desc, castableFormats);
			T.castableFormats = std::move(castableFormats);
			if (td.debugName) T.committedName = td.debugName;
			ZoneValue(T.committedBytes);
			T.live = Dx12TrackLive(static_cast<uint32_t>(LiveMemorySite::Textures), Dx12LiveKind(hp), T.committedBytes);
			Dx12NoteMemoryEvent("alloc", "Texture", T.committedBytes, td.debugName);

			auto handle = impl->resources.alloc(T);

			Resource ret{ handle, true };
			ret.impl = impl;
			ret.vt = &g_tex_rvt;

			out = MakeTexturePtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}

		// A created resource must state how long its contents live (ResourceDesc::contentLifetime).
		static bool RequireContentLifetime(const ResourceDesc& desc) noexcept {
			if (desc.contentLifetime != ContentLifetime::Unspecified) return true;
			spdlog::error("BasicRHI: '{}' was created without a content lifetime (ResourceDesc::contentLifetime)",
				desc.debugName ? desc.debugName : "(unnamed)");
			return false;
		}
		static Result d_createCommittedResource(Device* d, const ResourceDesc& td, ResourcePtr& out) noexcept {
			if (!RequireContentLifetime(td)) return Result::InvalidArgument;
			switch (td.type) {
			case ResourceType::Buffer: {
				const Result result = d_createCommittedBuffer(d, td, out);
				if (IsOk(result)) Dx12TapPlaced(static_cast<Dx12Device*>(d->impl), td, HeapHandle{}, 0, out);
				return result;
			}
			case ResourceType::Texture3D:
			case ResourceType::Texture2D:
			case ResourceType::Texture1D: {
				const Result result = d_createCommittedTexture(d, td, out);
				if (IsOk(result)) Dx12TapPlaced(static_cast<Dx12Device*>(d->impl), td, HeapHandle{}, 0, out);
				return result;
			}
			case ResourceType::Unknown: {
				BreakIfDebugging();
				return Result::InvalidArgument;
			}
			}
			BreakIfDebugging();
			return Result::Unexpected;
		}

		static uint32_t d_getDescriptorHandleIncrementSize(Device* d, DescriptorHeapType type) noexcept {
			const auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl || !impl->pNativeDevice) return 0;
			const D3D12_DESCRIPTOR_HEAP_TYPE t = ToDX(type);
			return (uint32_t)impl->pNativeDevice->GetDescriptorHandleIncrementSize(t);
		}

		static Result d_createTimeline(Device* d, uint64_t initial, const char* dbg, bool shared, TimelinePtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			Microsoft::WRL::ComPtr<ID3D12Fence> f;
			const auto flags = shared ? D3D12_FENCE_FLAG_SHARED : D3D12_FENCE_FLAG_NONE;
			if (const auto hr = impl->pNativeDevice->CreateFence(initial, flags, IID_PPV_ARGS(&f)); FAILED(hr)) {
				RHI_FAIL(ToRHI(hr));
			}
			if (dbg) { std::wstring w(dbg, dbg + ::strlen(dbg)); f->SetName(w.c_str()); }
			Dx12Timeline T(f, impl);
			T.lastSubmittedSignalValue = initial;
			T.debugName = dbg ? dbg : "";
			const auto h = impl->timelines.alloc(T);
			Timeline ret{ h };
			ret.impl = impl;
			ret.vt = &g_tlvt;
			out = MakeTimelinePtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}


		static void d_destroyTimeline(DeviceDeletionContext* d, TimelineHandle t) noexcept {
			// A queue that has not yet passed a wait or signal on the fence still references it when it is released.
			if (auto* TL = dx12_detail::Dev(d)->timelines.get(t)) {
				try {
					const std::lock_guard lock(g_dx12TimelineRefMutex);
					const uint64_t completed = TL->fence ? TL->fence->GetCompletedValue() : 0;
					for (const auto& ref : TL->queueRefs) {
						const uint64_t progress = ref.progress ? ref.progress->GetCompletedValue() : UINT64_MAX;
						if (progress != UINT64_MAX && progress < ref.progressValue)
							spdlog::error("D3D12 timeline '{}' destroyed while queue '{}' has not passed its {} of value {} (fence at {}; queue progress {} of {})",
								TL->debugName, Dx12QueueName(ref.queue), ref.wait ? "wait" : "signal", ref.value, completed, progress, ref.progressValue);
					}
				} catch (...) {
				}
			}
			dx12_detail::Dev(d)->timelines.free(t);
		}

		static Result d_createHeap(const Device* d, const HeapDesc& hd, HeapPtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl || !impl->pNativeDevice || hd.sizeBytes == 0) {
				RHI_FAIL(Result::InvalidArgument);
			}
			const D3D12_HEAP_PROPERTIES props = ToDxHeapProperties(hd.memory);

			D3D12_HEAP_DESC desc{};
			desc.SizeInBytes = hd.sizeBytes;
			desc.Alignment = (hd.alignment ? hd.alignment : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT);
			desc.Properties = props;
			desc.Flags = ToDX(hd.flags);

			Microsoft::WRL::ComPtr<ID3D12Heap> heap;
			{
				ZoneScopedN("RHI.DX12.CreateHeap");
				ZoneValue(hd.sizeBytes);
				if (const auto hr = Dx12AllocateWithRetry(impl, [&] { return impl->pNativeDevice->CreateHeap(&desc, IID_PPV_ARGS(&heap)); }); FAILED(hr)) {
					return ToRHI(hr);
				}
			}
			Dx12NoteMemoryEvent("alloc", "Heap", hd.sizeBytes, hd.debugName);

#ifdef _WIN32
			if (hd.debugName) { const std::wstring w(hd.debugName, hd.debugName + ::strlen(hd.debugName)); heap->SetName(w.c_str()); }
#endif

			Dx12Heap H(heap, hd.sizeBytes, impl);
			if (hd.debugName) H.name = hd.debugName;
			H.live = Dx12TrackLive(static_cast<uint32_t>(LiveMemorySite::Heaps), Dx12LiveKind(props), hd.sizeBytes);
			const auto h = impl->heaps.alloc(H);
			Dx12TapHeapCreated(impl, h, hd);
			Heap ret{ h };
			ret.impl = impl;
			ret.vt = &g_hevt;
			out = MakeHeapPtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}

		static void d_destroyHeap(DeviceDeletionContext* d, HeapHandle h) noexcept {
			auto* impl = dx12_detail::Dev(d);
			Dx12TapHeapFreed(impl, h);
			if (Dx12Heap* heap = impl->heaps.get(h); heap && heap->heap && impl->deferredFrees.On()) {
				// Packed buffers' shared resources hold the heap too: they go with the heap's entry.
				ID3D12Heap* object = heap->heap.Get();
				const MemorySegmentGroup group = Dx12LiveKind(object->GetDesc().Properties) == static_cast<uint32_t>(LiveMemoryKind::System)
					? MemorySegmentGroup::NonLocal : MemorySegmentGroup::Local;
				if (Dx12DeferRelease(impl, object, heap->live, heap->size, group, "Heap", heap->name.c_str())) {
					(void)heap->heap.Detach();
					impl->heaps.free(h);
					return;
				}
			}
			impl->deferredFrees.NoteInline();
			ZoneScopedN("RHI.DX12.ReleaseHeap");
			uint64_t bytes = 0;
			if (const Dx12Heap* heap = dx12_detail::Dev(d)->heaps.get(h)) {
				bytes = heap->size;
				ZoneValue(bytes);
				Dx12NoteMemoryEvent("free", "Heap", bytes, heap->name.c_str());
			}
			dx12_detail::Dev(d)->heaps.free(h);
			NoteFreedMemory(bytes);
		}

		static void d_setNameBuffer(Device* d, ResourceHandle b, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (auto* B = impl->resources.get(b)) {
				// A packed buffer's resource is its heap's: the name stays on the rhi side.
				if (B->packed) {
					B->name = n;
				} else {
					std::wstring w(n, n + ::strlen(n));
					B->res->SetName(w.c_str());
				}
				Dx12TapRenamed(*B, b, n);
			}
		}

		static void d_setNameTexture(Device* d, ResourceHandle t, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (auto* T = impl->resources.get(t)) {
				std::wstring w(n, n + ::strlen(n));
				T->res->SetName(w.c_str());
				Dx12TapRenamed(*T, t, n);
			}
		}

		static void d_setNameSampler(Device* d, SamplerHandle s, const char* n) noexcept {
			return; // TODO?
		}

		static void d_setNamePipelineLayout(Device* d, PipelineLayoutHandle p, const char* n) noexcept {
			return; // TODO?
		}

		static void d_setNamePipeline(Device* d, PipelineHandle p, const char* n) noexcept {
			if (!n) return;
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (auto* P = impl->pipelines.get(p)) {
				std::wstring w(n, n + ::strlen(n));
				// A ray tracing pipeline is a state object and has no pipeline state.
				if (P->stateObject) P->stateObject->SetName(w.c_str());
				else if (P->pso) P->pso->SetName(w.c_str());
			}
		}

		// IndirectPipelineSet is a Vulkan feature (indirect execution sets); D3D12 has no equivalent.
		static Result d_createIndirectPipelineSet(Device*, const IndirectPipelineSetDesc&, IndirectPipelineSetPtr& out) noexcept {
			out.Reset();
			return Result::Unsupported;
		}
		static Result d_updateIndirectPipelineSet(Device*, IndirectPipelineSetHandle, uint32_t, Span<PipelineHandle>) noexcept {
			return Result::Unsupported;
		}
		static void d_destroyIndirectPipelineSet(DeviceDeletionContext*, IndirectPipelineSetHandle) noexcept {}
		static void d_setNameIndirectPipelineSet(Device*, IndirectPipelineSetHandle, const char*) noexcept {}

		static void d_setNameCommandSignature(Device* d, CommandSignatureHandle cs, const char* n) noexcept {
			if (!n) return;
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (auto* CS = impl->commandSignatures.get(cs)) {
				std::wstring w(n, n + ::strlen(n));
				CS->sig->SetName(w.c_str());
			}
		}

		static void d_setNameDescriptorHeap(Device* d, DescriptorHeapHandle dh, const char* n) noexcept {
			if (!n) return;
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (auto* DH = impl->descHeaps.get(dh)) {
				std::wstring w(n, n + ::strlen(n));
				DH->heap->SetName(w.c_str());
			}
		}

		static void d_setNameTimeline(Device* d, TimelineHandle t, const char* n) noexcept {
			if (!n) return;
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (auto* TL = impl->timelines.get(t)) {
				TL->debugName = n;
				std::wstring w(n, n + ::strlen(n));
				TL->fence->SetName(w.c_str());
			}
		}

		static void d_setNameHeap(Device* d, HeapHandle h, const char* n) noexcept {
			if (!n) return;
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (auto* H = impl->heaps.get(h)) {
				std::wstring w(n, n + ::strlen(n));
				H->heap->SetName(w.c_str());
			}
		}

		static Result d_createPlacedTexture(Device* d, HeapHandle hh, uint64_t offset, const ResourceDesc& td, ResourcePtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}
			const auto* H = impl->heaps.get(hh); 
			if (!H || !H->heap) {
				RHI_FAIL(Result::InvalidArgument);
			}
			if (td.texture.width == 0 || td.texture.height == 0 || td.texture.format == Format::Unknown) {
				RHI_FAIL(Result::InvalidArgument);
			}
			const D3D12_RESOURCE_DESC1 desc = MakeTexDesc1(td);
			D3D12_CLEAR_VALUE* pClear = nullptr;
			D3D12_CLEAR_VALUE clear;
			if (td.texture.optimizedClear) {
				clear = ToDX(*td.texture.optimizedClear);
				pClear = &clear;
			}
			// Textures can specify InitialLayout (enhanced barriers)
			const D3D12_BARRIER_LAYOUT initialLayout = ToDX(td.texture.initialLayout);

			std::vector<DXGI_FORMAT> castableFormats;
			for (const auto& fmt : td.castableFormats) {
				castableFormats.push_back(ToDxgi(fmt));
			}

			Microsoft::WRL::ComPtr<ID3D12Resource> res;
			const HRESULT hr = impl->pNativeDevice->CreatePlacedResource2(
				H->heap.Get(),
				offset,
				&desc,
				initialLayout,
				pClear,
				/*numCastableFormats*/ static_cast<uint32_t>(castableFormats.size()),
				/*pCastableFormats*/ castableFormats.data(),
				IID_PPV_ARGS(&res));
			if (FAILED(hr)) {
				RHI_FAIL(ToRHI(hr));
			}
			if (td.debugName) res->SetName(std::wstring(td.debugName, td.debugName + ::strlen(td.debugName)).c_str());
			Dx12CaptureTexture(impl, res.Get(), initialLayout, castableFormats);
			Dx12Resource T(std::move(res), desc.Format, td.texture.width, td.texture.height,
				td.texture.mipLevels, (td.type == ResourceType::Texture3D) ? 1 : td.texture.depthOrLayers,
				(td.type == ResourceType::Texture3D) ? D3D12_RESOURCE_DIMENSION_TEXTURE3D
				: (td.type == ResourceType::Texture2D ? D3D12_RESOURCE_DIMENSION_TEXTURE2D
					: D3D12_RESOURCE_DIMENSION_TEXTURE1D),
				(td.type == ResourceType::Texture3D) ? td.texture.depthOrLayers : 1,
				impl);
			Dx12KeptNotePlacement(T, H->heap.Get(), offset,
				Dx12KeptListCheckMode() > 0 ? Dx12AllocationBytes(impl->pNativeDevice.Get(), desc, castableFormats) : 0);
			T.castableFormats = std::move(castableFormats);

			const auto handle = impl->resources.alloc(T);
			Resource ret(handle, true);
			ret.impl = impl;
			ret.vt = &g_tex_rvt;
			out = MakeTexturePtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}

		/** @brief A packed buffer: a range of the heap's shared buffer at a_offset, which the allocator chose (Dx12Packs). */
		static Result Dx12CreatePackedBuffer(Device* d, const HeapHandle hh, const uint64_t offset, const ResourceDesc& bd, D3D12_RESOURCE_FLAGS flags,
			ResourcePtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			auto* H = impl->heaps.get(hh);
			if (!H || !H->heap || !H->span) {
				RHI_FAIL(Result::InvalidArgument);
			}
			{
				std::scoped_lock lock(H->span->lock);
				if (!H->span->heap)
					H->span->heap = H->heap;
			}
			ID3D12Resource* span = Dx12HeapSpanBuffer(impl, *H->span, false);
			if (!span) {
				RHI_FAIL(Result::Failed);
			}
			if (offset % kPackedBufferAlignment != 0 || offset > H->span->size || bd.buffer.sizeBytes > H->span->size - offset) {
				spdlog::error("DX12 packed buffer '{}' ({} bytes) at {} does not fit its heap's shared buffer ({} bytes, 512-byte starts)",
					bd.debugName ? bd.debugName : "", bd.buffer.sizeBytes, offset, H->span->size);
				RHI_FAIL(Result::InvalidArgument);
			}
			if ((flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) && !(H->span->flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
				spdlog::error("DX12 packed buffer '{}' asks for unordered access in a heap that has none", bd.debugName ? bd.debugName : "");
				RHI_FAIL(Result::InvalidArgument);
			}
			Dx12Resource B(Microsoft::WRL::ComPtr<ID3D12Resource>(span), bd.buffer.sizeBytes, impl);
			B.buf.offset = offset;
			B.packed = true;
			B.packedFlags = flags;
			B.span = H->span;
			if (bd.debugName)
				B.name = bd.debugName;
			Dx12KeptNotePlacement(B, H->heap.Get(), offset, bd.buffer.sizeBytes);
			const auto handle = impl->resources.alloc(std::move(B));
			Resource ret{ handle, false };
			ret.impl = impl;
			ret.vt = &g_buf_rvt;
			out = MakeBufferPtr(d, ret, impl->selfWeak.lock());
			return Result::Ok;
		}

		static Result d_createPlacedBuffer(Device* d, const HeapHandle hh, const uint64_t offset, const ResourceDesc& bd, ResourcePtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}
			const auto* H = impl->heaps.get(hh); if (!H || !H->heap) {
				RHI_FAIL(Result::InvalidArgument);
			}
			if (bd.buffer.sizeBytes == 0) {
				return Result::InvalidArgument;
			}
			const D3D12_RESOURCE_FLAGS flags = ToDX(bd.resourceFlags);
			if (impl->packSmallBuffers && Dx12Packs(bd))
				return Dx12CreatePackedBuffer(d, hh, offset, bd, flags, out);
			const D3D12_RESOURCE_DESC1  desc = MakeBufferDesc1(bd.buffer.sizeBytes, flags);
			// Buffers must use UNDEFINED layout per spec
			const D3D12_BARRIER_LAYOUT initialLayout = D3D12_BARRIER_LAYOUT_UNDEFINED;

			std::vector<DXGI_FORMAT> castableFormats;
			for (const auto& fmt : bd.castableFormats) {
				castableFormats.push_back(ToDxgi(fmt));
			}

			Microsoft::WRL::ComPtr<ID3D12Resource> res;
			HRESULT hr = impl->pNativeDevice->CreatePlacedResource2(
				H->heap.Get(),
				offset,
				&desc,
				initialLayout,
				/*pOptimizedClearValue*/ nullptr,        // buffers: must be null
				/*numCastableFormats*/   static_cast<uint32_t>(castableFormats.size()),
				/*pCastableFormats*/   castableFormats.data(),
				IID_PPV_ARGS(&res));
			if (FAILED(hr)) {
				spdlog::error("DX12 placed buffer '{}' ({} bytes) at {} failed: 0x{:08x}", bd.debugName ? bd.debugName : "", bd.buffer.sizeBytes, offset,
					static_cast<uint32_t>(hr));
				RHI_FAIL(ToRHI(hr));
			}
			if (bd.debugName) res->SetName(std::wstring(bd.debugName, bd.debugName + ::strlen(bd.debugName)).c_str());
			Dx12Resource B(std::move(res), bd.buffer.sizeBytes, impl);
			Dx12KeptNotePlacement(B, H->heap.Get(), offset, bd.buffer.sizeBytes);
			const auto handle = impl->resources.alloc(B);
			Resource ret{ handle, false };
			ret.impl = impl;
			ret.vt = &g_buf_rvt;
			out = MakeBufferPtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}

		static Result d_createReservedBuffer(Device* d, const ResourceDesc& bd, ResourcePtr& out) noexcept {
			if (!RequireContentLifetime(bd)) return Result::InvalidArgument;
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl || bd.type != ResourceType::Buffer || bd.heapType != HeapType::DeviceLocal || bd.buffer.sizeBytes == 0) {
				RHI_FAIL(Result::InvalidArgument);
			}
			if (!Dx12ReservedBuffers(impl)) return Result::Unsupported;
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			desc.Width = bd.buffer.sizeBytes;
			desc.Height = 1;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			desc.Flags = ToDX(bd.resourceFlags);
			Microsoft::WRL::ComPtr<ID3D12Resource> res;
			const HRESULT hr = impl->pNativeDevice->CreateReservedResource2(&desc, D3D12_BARRIER_LAYOUT_UNDEFINED, nullptr, nullptr, 0, nullptr, IID_PPV_ARGS(&res));
			if (FAILED(hr)) {
				spdlog::error("DX12 reserved buffer '{}' ({} bytes) failed: 0x{:08x}", bd.debugName ? bd.debugName : "", bd.buffer.sizeBytes, static_cast<uint32_t>(hr));
				RHI_FAIL(ToRHI(hr));
			}
			if (bd.debugName) res->SetName(std::wstring(bd.debugName, bd.debugName + ::strlen(bd.debugName)).c_str());
			Dx12Resource made(std::move(res), bd.buffer.sizeBytes, impl);
			made.reserved = true;
			const auto handle = impl->resources.alloc(std::move(made));
			Resource ret{ handle, false };
			ret.impl = impl;
			ret.vt = &g_buf_rvt;
			out = MakeBufferPtr(d, ret, impl->selfWeak.lock());
			return Result::Ok;
		}

		static Result d_createPlacedResource(Device* d, const HeapHandle hh, const uint64_t offset, const ResourceDesc& rd, ResourcePtr& out) noexcept {
			if (!RequireContentLifetime(rd)) return Result::InvalidArgument;
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}
			auto* H = impl->heaps.get(hh); if (!H || !H->heap) {
				RHI_FAIL(Result::InvalidArgument);
			}
			switch (rd.type) {
			case ResourceType::Buffer: {
				const Result result = d_createPlacedBuffer(d, hh, offset, rd, out);
				if (IsOk(result)) Dx12TapPlaced(impl, rd, hh, offset, out);
				return result;
			}
			case ResourceType::Texture3D:
			case ResourceType::Texture2D:
			case ResourceType::Texture1D: {
				const Result result = d_createPlacedTexture(d, hh, offset, rd, out);
				if (IsOk(result)) Dx12TapPlaced(impl, rd, hh, offset, out);
				return result;
			}
			case ResourceType::Unknown: {
				BreakIfDebugging();
				return Result::InvalidArgument;
			}
			}
			BreakIfDebugging();
			return Result::Unexpected;
		}

		static Result d_createQueryPool(Device* d, const QueryPoolDesc& qd, QueryPoolPtr& out) noexcept {
			auto* dimpl = static_cast<Dx12Device*>(d->impl);
			if (!dimpl || qd.count == 0) {
				RHI_FAIL(Result::InvalidArgument);
			}
			D3D12_QUERY_HEAP_DESC desc{};
			desc.Count = qd.count;

			D3D12_QUERY_HEAP_TYPE type;
			bool usePSO1 = false;

			switch (qd.type) {
			case QueryType::Timestamp:
				desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
				type = desc.Type; break;

			case QueryType::Occlusion:
				desc.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
				type = desc.Type; break;

			case QueryType::PipelineStatistics: {
				// If mesh/task bits requested and supported -> use *_STATISTICS1
				bool needMesh = (qd.statsMask & (PS_TaskInvocations | PS_MeshInvocations | PS_MeshPrimitives)) != 0;

				D3D12_FEATURE_DATA_D3D12_OPTIONS9 opts9{};
				bool haveOpt9 = SUCCEEDED(dimpl->pNativeDevice->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS9, &opts9, sizeof(opts9)));
				bool canMeshStats = haveOpt9 && !!opts9.MeshShaderPipelineStatsSupported;

				if (needMesh && !canMeshStats && qd.requireAllStats) {
					RHI_FAIL(Result::InvalidArgument);
				}

				desc.Type = needMesh && canMeshStats
					? D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1
					: D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
				type = desc.Type;
				usePSO1 = (desc.Type == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1);
			} break;
			}

			Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
			if (const auto hr = dimpl->pNativeDevice->CreateQueryHeap(&desc, IID_PPV_ARGS(&heap)); FAILED(hr)) {
				RHI_FAIL(ToRHI(hr));
			}
			Dx12QueryPool qp(heap, type, qd.count, dimpl);
			qp.usePSO1 = usePSO1;

			const auto handle = dimpl->queryPools.alloc(qp);
			QueryPool ret{ handle };
			ret.impl = dimpl;
			ret.vt = &g_qpvt;

			out = MakeQueryPoolPtr(d, ret, static_cast<Dx12Device*>(d->impl)->selfWeak.lock());
			return Result::Ok;
		}

		static void d_destroyQueryPool(DeviceDeletionContext* d, QueryPoolHandle h) noexcept {
			dx12_detail::Dev(d)->queryPools.free(h);
		}

		static D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE Dx12AsType(RayTracingAccelerationStructureType type) noexcept {
			switch (type) {
			case RayTracingAccelerationStructureType::TopLevel: return D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
			case RayTracingAccelerationStructureType::BottomLevel:
			default: return D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			}
		}

		static D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS Dx12AsBuildFlags(RayTracingAccelerationStructureBuildFlags flags) noexcept {
			const uint32_t bits = static_cast<uint32_t>(flags);
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS out = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;
			if ((bits & RTASBuild_AllowUpdate) != 0) out |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
			if ((bits & RTASBuild_AllowCompaction) != 0) out |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
			if ((bits & RTASBuild_PreferFastTrace) != 0) out |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
			if ((bits & RTASBuild_PreferFastBuild) != 0) out |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
			if ((bits & RTASBuild_MinimizeMemory) != 0) out |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_MINIMIZE_MEMORY;
			return out;
		}

		static D3D12_RAYTRACING_GEOMETRY_FLAGS Dx12GeometryFlags(RayTracingGeometryFlags flags) noexcept {
			const uint32_t bits = static_cast<uint32_t>(flags);
			D3D12_RAYTRACING_GEOMETRY_FLAGS out = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
			if ((bits & RTGeometry_Opaque) != 0) out |= D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
			if ((bits & RTGeometry_NoDuplicateAnyHitInvocation) != 0) out |= D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION;
			return out;
		}

		static D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE Dx12AsCopyMode(RayTracingAccelerationStructureCopyMode mode) noexcept {
			switch (mode) {
			case RayTracingAccelerationStructureCopyMode::Compact: return D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT;
			case RayTracingAccelerationStructureCopyMode::Serialize: return D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_SERIALIZE;
			case RayTracingAccelerationStructureCopyMode::Deserialize: return D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_DESERIALIZE;
			case RayTracingAccelerationStructureCopyMode::Clone:
			default: return D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_CLONE;
			}
		}

		static D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_TYPE Dx12AsPropertyType(RayTracingAccelerationStructureProperty property) noexcept {
			switch (property) {
			case RayTracingAccelerationStructureProperty::SerializationSize: return D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_SERIALIZATION;
			case RayTracingAccelerationStructureProperty::CurrentSize: return D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_CURRENT_SIZE;
			case RayTracingAccelerationStructureProperty::CompactedSize:
			default: return D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
			}
		}

		static D3D12_GPU_VIRTUAL_ADDRESS Dx12BufferAddress(Dx12Device* impl, GpuBufferAddress address) noexcept {
			if (!impl || !address.buffer.valid()) return 0;
			Dx12Resource* resource = impl->resources.get(address.buffer);
			if (!resource || !resource->res || resource->kind != Dx12ResourceKind::Buffer) return 0;
			return resource->BufferAddress() + address.offset;
		}

		static D3D12_GPU_VIRTUAL_ADDRESS Dx12BufferAddress(Dx12Device* impl, GpuBufferRange range) noexcept {
			return Dx12BufferAddress(impl, GpuBufferAddress{ range.buffer, range.offset });
		}

		static D3D12_GPU_VIRTUAL_ADDRESS Dx12AccelerationStructureAddress(Dx12Device* impl, AccelerationStructureHandle handle) noexcept {
			if (!impl || !handle.valid()) return 0;
			Dx12AccelerationStructure* as = impl->accelerationStructures.get(handle);
			if (!as) return 0;
			return Dx12BufferAddress(impl, GpuBufferAddress{ as->storage, as->storageOffset });
		}

		// Layouts the GPU reads directly. A mismatch here fails silently as garbage geometry, so check every field.
#define BASICRHI_DXR2_FIELD(rhiType, rhiField, nativeType, nativeField) \
		static_assert(offsetof(rhiType, rhiField) == offsetof(nativeType, nativeField), #rhiType "::" #rhiField " does not match " #nativeType "::" #nativeField)
		static_assert(sizeof(PackedDxr2ClusterBuildTriangleInfo) == sizeof(D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS));
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, clusterID, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, ClusterID);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, clusterFlags, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, ClusterFlags);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, triangleCount, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, TriangleCount);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, uniqueVertexIndexCount, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, UniqueVertexIndexCount);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, baseGeometryIndexAndFlags, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, BaseGeometryIndexAndFlags);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, opacityMicromapBaseLocation, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, OpacityMicromapBaseLocation);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, vertexBufferStride, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, VertexBufferStride);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, indexBufferStride, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, IndexBufferStride);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, opacityMicromapIndexBufferStride, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, OpacityMicromapIndexBufferStride);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, geometryIndexAndFlagsBufferStride, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, GeometryIndexAndFlagsArrayStride);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, positionTruncateBitCount, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, PositionTruncateBitCount);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, vertexBuffer, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, VertexBuffer);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, indexBuffer, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, IndexBuffer);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, geometryIndexAndFlagsBuffer, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, GeometryIndexAndFlagsArray);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, geometryIndexAndFlagsIndexBuffer, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, GeometryIndexAndFlagsIndexBuffer);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, opacityMicromapArray, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, OpacityMicromapArray);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleInfo, opacityMicromapIndexBuffer, D3D12_RTAS_OPERATION_BUILD_CLAS_FROM_TRIANGLES_ARGS, OpacityMicromapIndexBuffer);
		static_assert(sizeof(PackedDxr2ClusterBuildTriangleTemplateInfo) == sizeof(D3D12_RTAS_OPERATION_BUILD_CLUSTER_TEMPLATES_FROM_TRIANGLES_ARGS));
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleTemplateInfo, instantiationBoundingBoxLimit, D3D12_RTAS_OPERATION_BUILD_CLUSTER_TEMPLATES_FROM_TRIANGLES_ARGS, InstantiationBoundingBoxLimit);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterBuildTriangleTemplateInfo, compressed1Header, D3D12_RTAS_OPERATION_BUILD_CLUSTER_TEMPLATES_FROM_TRIANGLES_ARGS, Compressed1.Header);
		static_assert(sizeof(PackedDxr2ClusterInstantiateTemplateInfo) == sizeof(D3D12_RTAS_OPERATION_INSTANTIATE_CLUSTER_TEMPLATES_ARGS));
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterInstantiateTemplateInfo, geometryIndexOffset, D3D12_RTAS_OPERATION_INSTANTIATE_CLUSTER_TEMPLATES_ARGS, GeometryIndexOffset);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterInstantiateTemplateInfo, clusterIdOffset, D3D12_RTAS_OPERATION_INSTANTIATE_CLUSTER_TEMPLATES_ARGS, ClusterIdOffset);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterInstantiateTemplateInfo, clusterTemplateAddress, D3D12_RTAS_OPERATION_INSTANTIATE_CLUSTER_TEMPLATES_ARGS, ClusterTemplate);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterInstantiateTemplateInfo, vertexBufferStartAddress, D3D12_RTAS_OPERATION_INSTANTIATE_CLUSTER_TEMPLATES_ARGS, VertexBuffer.StartAddress);
		BASICRHI_DXR2_FIELD(PackedDxr2ClusterInstantiateTemplateInfo, vertexBufferStrideInBytes, D3D12_RTAS_OPERATION_INSTANTIATE_CLUSTER_TEMPLATES_ARGS, VertexBuffer.StrideInBytes);
		static_assert(sizeof(PackedDxr2PartitionedTlasWriteInstanceData) == sizeof(D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS));
		BASICRHI_DXR2_FIELD(PackedDxr2PartitionedTlasWriteInstanceData, transform, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS, Transform);
		BASICRHI_DXR2_FIELD(PackedDxr2PartitionedTlasWriteInstanceData, instanceID, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS, InstanceID);
		BASICRHI_DXR2_FIELD(PackedDxr2PartitionedTlasWriteInstanceData, instanceMask, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS, InstanceMask);
		BASICRHI_DXR2_FIELD(PackedDxr2PartitionedTlasWriteInstanceData, instanceContributionToHitGroupIndex, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS, InstanceContributionToHitGroupIndex);
		BASICRHI_DXR2_FIELD(PackedDxr2PartitionedTlasWriteInstanceData, instanceFlags, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS, InstanceFlags);
		BASICRHI_DXR2_FIELD(PackedDxr2PartitionedTlasWriteInstanceData, accelerationStructure, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS, AccelerationStructure);
		BASICRHI_DXR2_FIELD(PackedDxr2PartitionedTlasWriteInstanceData, instanceIndex, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS, InstanceIndex);
		BASICRHI_DXR2_FIELD(PackedDxr2PartitionedTlasWriteInstanceData, partitionIndex, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS, PartitionIndex);
		BASICRHI_DXR2_FIELD(PackedDxr2PartitionedTlasWriteInstanceData, explicitAabb, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_WRITE_INSTANCE_ARGS, ExplicitAABB);
		// The shared layouts.
		static_assert(sizeof(PackedRayTracingClusterBuildBottomLevelInfo) == sizeof(D3D12_RTAS_OPERATION_BUILD_BLAS_FROM_CLAS_ARGS));
		BASICRHI_DXR2_FIELD(PackedRayTracingClusterBuildBottomLevelInfo, clusterReferencesCount, D3D12_RTAS_OPERATION_BUILD_BLAS_FROM_CLAS_ARGS, ClasAddressCount);
		BASICRHI_DXR2_FIELD(PackedRayTracingClusterBuildBottomLevelInfo, clusterReferencesStride, D3D12_RTAS_OPERATION_BUILD_BLAS_FROM_CLAS_ARGS, ClasAddressStride);
		BASICRHI_DXR2_FIELD(PackedRayTracingClusterBuildBottomLevelInfo, clusterReferences, D3D12_RTAS_OPERATION_BUILD_BLAS_FROM_CLAS_ARGS, ClasAddressArray);
		static_assert(sizeof(PackedRayTracingClusterMoveObjectsInfo) == sizeof(D3D12_RTAS_OPERATION_MOVE_CLUSTER_OBJECTS_ARGS));
		static_assert(sizeof(PackedRayTracingPartitionedTlasIndirectCommand) == sizeof(D3D12_RTAS_PARTITIONED_TLAS_OPERATION));
		BASICRHI_DXR2_FIELD(PackedRayTracingPartitionedTlasIndirectCommand, operationType, D3D12_RTAS_PARTITIONED_TLAS_OPERATION, Type);
		BASICRHI_DXR2_FIELD(PackedRayTracingPartitionedTlasIndirectCommand, argumentCount, D3D12_RTAS_PARTITIONED_TLAS_OPERATION, ArgCount);
		BASICRHI_DXR2_FIELD(PackedRayTracingPartitionedTlasIndirectCommand, argumentDataStartAddress, D3D12_RTAS_PARTITIONED_TLAS_OPERATION, ArgData.StartAddress);
		BASICRHI_DXR2_FIELD(PackedRayTracingPartitionedTlasIndirectCommand, argumentDataStrideInBytes, D3D12_RTAS_PARTITIONED_TLAS_OPERATION, ArgData.StrideInBytes);
		static_assert(sizeof(PackedRayTracingPartitionedTlasUpdateInstanceData) == sizeof(D3D12_RTAS_PARTITIONED_TLAS_OPERATION_UPDATE_INSTANCE_ARGS));
		BASICRHI_DXR2_FIELD(PackedRayTracingPartitionedTlasUpdateInstanceData, instanceIndex, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_UPDATE_INSTANCE_ARGS, InstanceIndex);
		BASICRHI_DXR2_FIELD(PackedRayTracingPartitionedTlasUpdateInstanceData, instanceContributionToHitGroupIndex, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_UPDATE_INSTANCE_ARGS, InstanceContributionToHitGroupIndex);
		BASICRHI_DXR2_FIELD(PackedRayTracingPartitionedTlasUpdateInstanceData, accelerationStructure, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_UPDATE_INSTANCE_ARGS, AccelerationStructure);
		static_assert(sizeof(PackedRayTracingPartitionedTlasWritePartitionTranslationData) == sizeof(D3D12_RTAS_PARTITIONED_TLAS_OPERATION_TRANSLATE_PARTITION_ARGS));
		BASICRHI_DXR2_FIELD(PackedRayTracingPartitionedTlasWritePartitionTranslationData, partitionIndex, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_TRANSLATE_PARTITION_ARGS, PartitionIndex);
		BASICRHI_DXR2_FIELD(PackedRayTracingPartitionedTlasWritePartitionTranslationData, partitionTranslation, D3D12_RTAS_PARTITIONED_TLAS_OPERATION_TRANSLATE_PARTITION_ARGS, PartitionTranslation);
#undef BASICRHI_DXR2_FIELD
		static_assert(static_cast<uint32_t>(RayTracingPartitionedTlasOperationType::WriteInstance) == D3D12_RTAS_PARTITIONED_TLAS_OPERATION_TYPE_WRITE_INSTANCE);
		static_assert(static_cast<uint32_t>(RayTracingPartitionedTlasOperationType::UpdateInstance) == D3D12_RTAS_PARTITIONED_TLAS_OPERATION_TYPE_UPDATE_INSTANCE);
		static_assert(static_cast<uint32_t>(RayTracingPartitionedTlasOperationType::WritePartitionTranslation) == D3D12_RTAS_PARTITIONED_TLAS_OPERATION_TYPE_TRANSLATE_PARTITION);
		static_assert(static_cast<uint32_t>(RTClusterGeometry_Opaque) << 29 == static_cast<uint32_t>(D3D12_RTAS_CLUSTERED_GEOMETRY_FLAG_OPAQUE));
		static_assert(static_cast<uint32_t>(RTClusterGeometry_NoDuplicateAnyHitInvocation) << 29 == static_cast<uint32_t>(D3D12_RTAS_CLUSTERED_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION));
		static_assert(static_cast<uint32_t>(RTASAddressResolution_IndirectedDstImplicitData) == D3D12_RTAS_OPERATION_ADDRESS_RESOLUTION_FLAG_INDIRECTED_BATCH_RESULT);
		static_assert(static_cast<uint32_t>(RTASAddressResolution_IndirectedScratchData) == D3D12_RTAS_OPERATION_ADDRESS_RESOLUTION_FLAG_INDIRECTED_BATCH_SCRATCH);
		static_assert(static_cast<uint32_t>(RTASAddressResolution_IndirectedDstAddressArray) == D3D12_RTAS_OPERATION_ADDRESS_RESOLUTION_FLAG_INDIRECTED_DESTINATION_ADDRESS_ARRAY);
		static_assert(static_cast<uint32_t>(RTASAddressResolution_IndirectedDstSizesArray) == D3D12_RTAS_OPERATION_ADDRESS_RESOLUTION_FLAG_INDIRECTED_RESULT_SIZE_ARRAY);
		static_assert(static_cast<uint32_t>(RTASAddressResolution_IndirectedSrcInfosArray) == D3D12_RTAS_OPERATION_ADDRESS_RESOLUTION_FLAG_INDIRECTED_INDIRECT_ARGUMENT_ARRAY);
		static_assert(static_cast<uint32_t>(RTASAddressResolution_IndirectedSrcInfosCount) == D3D12_RTAS_OPERATION_ADDRESS_RESOLUTION_FLAG_INDIRECTED_INDIRECT_ARGUMENT_COUNT);

		static D3D12_RTAS_OPERATION_FLAGS Dx12RtasOperationFlags(RayTracingAccelerationStructureBuildFlags flags) noexcept {
			const uint32_t bits = static_cast<uint32_t>(flags);
			D3D12_RTAS_OPERATION_FLAGS out = D3D12_RTAS_OPERATION_FLAG_NONE;
			if ((bits & RTASBuild_PreferFastTrace) != 0) out |= D3D12_RTAS_OPERATION_FLAG_FAST_TRACE;
			else if ((bits & RTASBuild_PreferFastBuild) != 0) out |= D3D12_RTAS_OPERATION_FLAG_FAST_OPERATION;
			return out;
		}

		static D3D12_RTAS_OPERATION_MODE Dx12RtasOperationMode(RayTracingRtasOperationMode mode) noexcept {
			switch (mode) {
			case RayTracingRtasOperationMode::ExplicitDestinations: return D3D12_RTAS_OPERATION_MODE_EXPLICIT_DESTINATIONS;
			case RayTracingRtasOperationMode::ComputeSizes: return D3D12_RTAS_OPERATION_MODE_GET_SIZES;
			case RayTracingRtasOperationMode::ImplicitDestinations:
			default: return D3D12_RTAS_OPERATION_MODE_IMPLICIT_DESTINATIONS;
			}
		}

		static bool Dx12ClusterVertexFormat(RayTracingClusterVertexFormat format, D3D12_VERTEX_FORMAT& out) noexcept {
			switch (format) {
			case RayTracingClusterVertexFormat::Float32x3: out = D3D12_VERTEX_FORMAT_FLOAT32_3; return true;
			case RayTracingClusterVertexFormat::Float16x3: out = D3D12_VERTEX_FORMAT_FLOAT16_3; return true;
			case RayTracingClusterVertexFormat::Snorm16x3: out = D3D12_VERTEX_FORMAT_SNORM16_3; return true;
			case RayTracingClusterVertexFormat::Compressed1: out = D3D12_VERTEX_FORMAT_COMPRESSED1; return true;
			default: return false; // D3D12 has no four-component position formats.
			}
		}

		static bool Dx12ClusterIndexFormat(RayTracingClusterIndexFormat format, D3D12_INDEX_FORMAT& out) noexcept {
			switch (format) {
			case RayTracingClusterIndexFormat::Uint8: out = D3D12_INDEX_FORMAT_UINT8; return true;
			case RayTracingClusterIndexFormat::Uint16: out = D3D12_INDEX_FORMAT_UINT16; return true;
			case RayTracingClusterIndexFormat::Uint32: out = D3D12_INDEX_FORMAT_UINT32; return true;
			default: return false; // None is not valid for cluster positions.
			}
		}

		static D3D12_RTAS_PARTITIONED_TLAS_FLAGS Dx12PartitionedTlasFlags(const RayTracingPartitionedTlasInputsDesc& inputs) noexcept {
			const uint32_t bits = static_cast<uint32_t>(inputs.flags);
			D3D12_RTAS_PARTITIONED_TLAS_FLAGS out = D3D12_RTAS_PARTITIONED_TLAS_FLAG_NONE;
			if ((bits & RTASBuild_PreferFastTrace) != 0) out |= D3D12_RTAS_PARTITIONED_TLAS_FLAG_FAST_TRACE;
			else if ((bits & RTASBuild_PreferFastBuild) != 0) out |= D3D12_RTAS_PARTITIONED_TLAS_FLAG_FAST_BUILD;
			if (inputs.enablePartitionTranslation) out |= D3D12_RTAS_PARTITIONED_TLAS_FLAG_ENABLE_PARTITION_TRANSLATION;
			return out;
		}

		// D3D12_RTAS_OPERATION_INPUTS points at one of these, so they have to outlive the call.
		struct Dx12RtasInputStorage {
			D3D12_RTAS_OPERATION_INPUTS inputs{};
			D3D12_RTAS_CLUSTER_TRIANGLES_INPUTS_DESC triangles{};
			D3D12_RTAS_CLUSTER_TEMPLATE_TRIANGLES_INPUTS_DESC templateTriangles{};
			D3D12_RTAS_INSTANTIATE_CLUSTER_TEMPLATE_INPUTS_DESC instantiate{};
			D3D12_RTAS_CLAS_INPUTS_DESC bottomLevel{};
			D3D12_RTAS_CLUSTER_MOVES_DESC moves{};
			D3D12_RTAS_PARTITIONED_TLAS_INPUTS_DESC partitioned{};
		};

		// partitionedFallback: the execute path also accepts partitioned inputs from the operation's own data.
		static bool Dx12FillRtasInputs(const RayTracingRtasOperationInputs& src, const RayTracingPartitionedTlasInputsDesc* partitionedFallback, Dx12RtasInputStorage& out) noexcept {
			out = {};
			D3D12_RTAS_OPERATION_FLAGS flags = Dx12RtasOperationFlags(src.flags);
			if (src.allowOpacityMicromaps) flags |= D3D12_RTAS_OPERATION_FLAG_ALLOW_OMM;
			const D3D12_RTAS_OPERATION_MODE mode = Dx12RtasOperationMode(src.operationMode);
			// NONE: no OMM index buffer. A non-null per-argument OpacityMicromapArray then indexes sequentially.
			const auto ommIndexFormat = [](const RayTracingClusterTriangleInputsDesc& triangles, D3D12_INDEX_FORMAT& out) noexcept {
				out = D3D12_INDEX_FORMAT_NONE;
				return triangles.opacityMicromapIndexFormat == RayTracingClusterIndexFormat::None || Dx12ClusterIndexFormat(triangles.opacityMicromapIndexFormat, out);
			};
			const auto limits = [&](const RayTracingClusterTriangleInputsDesc& triangles) {
				D3D12_RTAS_CLUSTER_LIMITS value{};
				value.MaxArgCount = src.maxAccelerationStructureCount;
				value.MaxGeometryIndexValue = triangles.maxGeometryIndexValue;
				value.MaxUniqueGeometryIndexAndFlagsCountPerCluster = triangles.maxClusterUniqueGeometryCount;
				value.MaxTriangleCountPerCluster = triangles.maxClusterTriangleCount;
				value.MaxUniqueVertexIndexCountPerCluster = triangles.maxClusterVertexCount;
				value.MaxTotalTriangleCount = triangles.maxTotalTriangleCount;
				value.MaxSumOfUniqueVertexIndexCounts = triangles.maxTotalVertexCount;
				value.MaxOpacityMicromapIndicesPerCluster = triangles.opacityMicromapIndexFormat != RayTracingClusterIndexFormat::None ? triangles.maxOpacityMicromapIndicesPerCluster : 0;
				return value;
			};

			switch (src.operationType) {
			case RayTracingRtasOperationType::BuildTriangleCluster: {
				if (!src.triangleClusters) return false;
				const auto& triangles = *src.triangleClusters;
				out.inputs.Type = D3D12_RTAS_OPERATION_TYPE_BUILD_CLAS_FROM_TRIANGLES;
				out.triangles.ClusterLimits = limits(triangles);
				out.triangles.Flags = flags;
				out.triangles.Mode = mode;
				out.triangles.GeometryIndexAndFlagsIndexFormat = D3D12_INDEX_FORMAT_NONE;
				if (!ommIndexFormat(triangles, out.triangles.OpacityMicromapIndexFormat)) return false;
				// A union in D3D12: the truncation count for uncompressed positions, the block size cap for Compressed1.
				out.triangles.MinPositionTruncateBitCount = triangles.vertexFormat == RayTracingClusterVertexFormat::Compressed1
					? triangles.maxCompressedClusterPositionsSize
					: triangles.minPositionTruncateBitCount;
				if (!Dx12ClusterVertexFormat(triangles.vertexFormat, out.triangles.VertexFormat)
					|| !Dx12ClusterIndexFormat(triangles.indexFormat, out.triangles.IndexFormat)) return false;
				out.inputs.pClusterTrianglesDesc = &out.triangles;
				return true;
			}
			case RayTracingRtasOperationType::BuildTriangleClusterTemplate: {
				if (!src.triangleClusters) return false;
				const auto& triangles = *src.triangleClusters;
				out.inputs.Type = D3D12_RTAS_OPERATION_TYPE_BUILD_CLUSTER_TEMPLATES_FROM_TRIANGLES;
				out.templateTriangles.ClusterLimits = limits(triangles);
				out.templateTriangles.Flags = flags;
				out.templateTriangles.Mode = mode;
				out.templateTriangles.GeometryIndexAndFlagsIndexFormat = D3D12_INDEX_FORMAT_NONE;
				if (!ommIndexFormat(triangles, out.templateTriangles.OpacityMicromapIndexFormat)) return false;
				if (!Dx12ClusterVertexFormat(triangles.vertexFormat, out.templateTriangles.VertexInstantiationFormat)
					|| !Dx12ClusterIndexFormat(triangles.indexFormat, out.templateTriangles.IndexFormat)) return false;
				out.templateTriangles.VertexHintFormat = out.templateTriangles.VertexInstantiationFormat;
				out.inputs.pClusterTemplateTrianglesDesc = &out.templateTriangles;
				return true;
			}
			case RayTracingRtasOperationType::InstantiateTriangleCluster: {
				if (!src.triangleClusters) return false;
				const auto& triangles = *src.triangleClusters;
				out.inputs.Type = D3D12_RTAS_OPERATION_TYPE_INSTANTIATE_CLUSTER_TEMPLATES;
				out.instantiate.ClusterLimits = limits(triangles);
				out.instantiate.Flags = flags;
				out.instantiate.Mode = mode;
				if (!Dx12ClusterVertexFormat(triangles.vertexFormat, out.instantiate.VertexSourceFormat)) return false;
				out.inputs.pInstantiateClusterTemplateDesc = &out.instantiate;
				return true;
			}
			case RayTracingRtasOperationType::BuildClustersBottomLevel: {
				if (!src.clustersBottomLevel) return false;
				out.inputs.Type = D3D12_RTAS_OPERATION_TYPE_BUILD_BLAS_FROM_CLAS;
				out.bottomLevel.Flags = flags;
				out.bottomLevel.MaxArgCount = src.maxAccelerationStructureCount;
				out.bottomLevel.Mode = mode;
				out.bottomLevel.MaxTotalClasCount = src.clustersBottomLevel->maxTotalClusterCount;
				out.bottomLevel.MaxClasCountPerArg = src.clustersBottomLevel->maxClusterCountPerAccelerationStructure;
				out.inputs.pClasDesc = &out.bottomLevel;
				return true;
			}
			case RayTracingRtasOperationType::MoveObjects: {
				if (!src.moveObjects) return false;
				out.inputs.Type = D3D12_RTAS_OPERATION_TYPE_MOVE_CLUSTER_OBJECTS;
				out.moves.Flags = src.moveObjects->noMoveOverlap ? D3D12_RTAS_CLUSTER_MOVE_OPERATION_FLAG_NO_OVERLAP : D3D12_RTAS_CLUSTER_MOVE_OPERATION_FLAG_NONE;
				if (src.allowOpacityMicromaps) out.moves.Flags |= D3D12_RTAS_CLUSTER_MOVE_OPERATION_FLAG_ALLOW_OMM;
				out.moves.MaxArgCount = src.maxAccelerationStructureCount;
				out.moves.Mode = mode;
				out.moves.MaxBytesMoved = src.moveObjects->maxMovedBytes;
				switch (src.moveObjects->type) {
				case RayTracingClusterAccelerationStructureType::ClustersBottomLevel: out.moves.Type = D3D12_RTAS_MOVE_OPERATION_TYPE_CLUSTER_BOTTOM_LEVEL_ACCELERATION_STRUCTURE; break;
				case RayTracingClusterAccelerationStructureType::TriangleClusterTemplate: out.moves.Type = D3D12_RTAS_MOVE_OPERATION_TYPE_CLUSTER_TEMPLATE; break;
				case RayTracingClusterAccelerationStructureType::TriangleCluster:
				default: out.moves.Type = D3D12_RTAS_MOVE_OPERATION_TYPE_CLUSTER_LEVEL_ACCELERATION_STRUCTURE; break;
				}
				out.inputs.pClusterMovesDesc = &out.moves;
				return true;
			}
			case RayTracingRtasOperationType::BuildPartitionedTopLevel: {
				const RayTracingPartitionedTlasInputsDesc* partitioned = src.partitionedTopLevel ? src.partitionedTopLevel : partitionedFallback;
				if (!partitioned) return false;
				out.inputs.Type = D3D12_RTAS_OPERATION_TYPE_PARTITIONED_TLAS;
				out.partitioned.Flags = Dx12PartitionedTlasFlags(*partitioned);
				out.partitioned.InstanceCount = partitioned->instanceCount;
				out.partitioned.MaxInstancePerPartitionCount = partitioned->maxInstancePerPartitionCount;
				out.partitioned.PartitionCount = partitioned->partitionCount;
				out.partitioned.MaxInstanceInGlobalPartitionCount = partitioned->maxInstanceInGlobalPartitionCount;
				out.inputs.pPartitionedTLASInputsDesc = &out.partitioned;
				return true;
			}
			case RayTracingRtasOperationType::GetClusterTemplateIndices:
			default:
				return false; // No D3D12 equivalent: see RayTracingFeatureInfo::clusterTemplateIndexFetch.
			}
		}

		struct Dx12BuildInputsStorage {
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
			std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geometries;
		};

		static bool Dx12FillBuildInputs(Dx12Device* impl, const AccelerationStructureBuildInputs& src, Dx12BuildInputsStorage& out) noexcept {
			if (!impl) return false;
			out = {};
			out.inputs.Type = Dx12AsType(src.type);
			out.inputs.Flags = Dx12AsBuildFlags(src.flags);
			out.inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

			if (src.type == RayTracingAccelerationStructureType::TopLevel) {
				if (src.geometries.size != 1 || src.geometries[0].type != RayTracingGeometryType::Instances) return false;
				const RayTracingInstanceGeometryDesc& instances = src.geometries[0].instances;
				const D3D12_GPU_VIRTUAL_ADDRESS instanceDescs = Dx12BufferAddress(impl, instances.instanceBuffer);
				if (instanceDescs == 0 || instances.count == 0) return false;
				out.inputs.NumDescs = instances.count;
				out.inputs.InstanceDescs = instanceDescs;
				return true;
			}

			if (src.geometries.size == 0) return false;
			out.geometries.reserve(src.geometries.size);
			for (const RayTracingGeometryDesc& geometry : src.geometries) {
				D3D12_RAYTRACING_GEOMETRY_DESC native{};
				native.Flags = Dx12GeometryFlags(geometry.flags);
				switch (geometry.type) {
				case RayTracingGeometryType::Triangles: {
					const auto& triangles = geometry.triangles;
					const D3D12_GPU_VIRTUAL_ADDRESS vertexAddress = Dx12BufferAddress(impl, triangles.vertexBuffer);
					if (vertexAddress == 0 || triangles.vertexCount == 0 || triangles.vertexStride == 0) return false;
					native.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
					native.Triangles.VertexBuffer.StartAddress = vertexAddress;
					native.Triangles.VertexBuffer.StrideInBytes = triangles.vertexStride;
					native.Triangles.VertexCount = triangles.vertexCount;
					native.Triangles.VertexFormat = ToDxgi(triangles.vertexFormat);
					if (native.Triangles.VertexFormat == DXGI_FORMAT_UNKNOWN) return false;
					if (triangles.indexCount != 0) {
						const D3D12_GPU_VIRTUAL_ADDRESS indexAddress = Dx12BufferAddress(impl, triangles.indexBuffer);
						if (indexAddress == 0) return false;
						native.Triangles.IndexBuffer = indexAddress;
						native.Triangles.IndexCount = triangles.indexCount;
						native.Triangles.IndexFormat = ToDxgi(triangles.indexFormat);
						if (native.Triangles.IndexFormat != DXGI_FORMAT_R16_UINT && native.Triangles.IndexFormat != DXGI_FORMAT_R32_UINT) return false;
					}
					if (triangles.transform3x4Buffer.buffer.valid()) {
						native.Triangles.Transform3x4 = Dx12BufferAddress(impl, triangles.transform3x4Buffer);
						if (native.Triangles.Transform3x4 == 0) return false;
					}
				} break;
				case RayTracingGeometryType::Aabbs: {
					const auto& aabbs = geometry.aabbs;
					const D3D12_GPU_VIRTUAL_ADDRESS aabbAddress = Dx12BufferAddress(impl, aabbs.aabbBuffer);
					if (aabbAddress == 0 || aabbs.count == 0 || aabbs.stride == 0) return false;
					native.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_PROCEDURAL_PRIMITIVE_AABBS;
					native.AABBs.AABBCount = aabbs.count;
					native.AABBs.AABBs.StartAddress = aabbAddress;
					native.AABBs.AABBs.StrideInBytes = aabbs.stride;
				} break;
				case RayTracingGeometryType::Instances:
				default:
					return false;
				}
				out.geometries.push_back(native);
			}

			out.inputs.NumDescs = static_cast<UINT>(out.geometries.size());
			out.inputs.pGeometryDescs = out.geometries.data();
			return true;
		}

		static Result d_getAccelerationStructurePrebuildInfo(Device* d, const AccelerationStructureBuildInputs& inputs, AccelerationStructurePrebuildInfo* out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d ? d->impl : nullptr);
			if (!impl || !impl->pNativeDevice || !out) {
				RHI_FAIL(Result::InvalidArgument);
			}
			Dx12BuildInputsStorage storage{};
			if (!Dx12FillBuildInputs(impl, inputs, storage)) {
				*out = {};
				RHI_FAIL(Result::InvalidArgument);
			}

			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO native{};
			impl->pNativeDevice->GetRaytracingAccelerationStructurePrebuildInfo(&storage.inputs, &native);
			out->resultDataMaxSizeInBytes = native.ResultDataMaxSizeInBytes;
			out->scratchDataSizeInBytes = native.ScratchDataSizeInBytes;
			out->updateScratchDataSizeInBytes = native.UpdateScratchDataSizeInBytes;
			return native.ResultDataMaxSizeInBytes != 0 ? Result::Ok : Result::Unsupported;
		}

		static Result d_createAccelerationStructure(Device* d, const AccelerationStructureDesc& desc, AccelerationStructurePtr& out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d ? d->impl : nullptr);
			if (!impl || !desc.storage.valid() || desc.sizeBytes == 0) {
				out.Reset();
				RHI_FAIL(Result::InvalidArgument);
			}
			Dx12Resource* storage = impl->resources.get(desc.storage);
			if (!storage || !storage->res || storage->kind != Dx12ResourceKind::Buffer || desc.storageOffset + desc.sizeBytes > storage->buf.size) {
				out.Reset();
				RHI_FAIL(Result::InvalidArgument);
			}

			const auto handle = impl->accelerationStructures.alloc(Dx12AccelerationStructure(desc.type, desc.storage, desc.storageOffset, desc.sizeBytes, impl));
			AccelerationStructure ret{ handle };
			ret.impl = impl;
			ret.vt = &g_asvt;
			if (desc.debugName && !storage->packed) {
				storage->res->SetName(s2ws(desc.debugName).c_str());
			}
			out = MakeAccelerationStructurePtr(d, ret, impl->selfWeak.lock());
			return Result::Ok;
		}

		static uint64_t d_getAccelerationStructureDeviceAddress(Device* d, AccelerationStructureHandle handle) noexcept {
			auto* impl = static_cast<Dx12Device*>(d ? d->impl : nullptr);
			return Dx12AccelerationStructureAddress(impl, handle);
		}

		static uint64_t d_getBufferDeviceAddress(Device* d, GpuBufferAddress address) noexcept {
			auto* impl = static_cast<Dx12Device*>(d ? d->impl : nullptr);
			return Dx12BufferAddress(impl, address);
		}

		static BufferViewRef d_getBufferViewRef(Device* d, GpuBufferAddress address) noexcept {
			return Dx12ViewRef(static_cast<Dx12Device*>(d ? d->impl : nullptr), address);
		}

		static Result d_retargetBufferViewRef(Device* d, ResourceHandle from, ResourceHandle to) noexcept {
			return Dx12RetargetViewRef(static_cast<Dx12Device*>(d ? d->impl : nullptr), from, to);
		}

		static bool d_hasBufferViewRef(Device* d, ResourceHandle handle) noexcept {
			return Dx12HasViewRef(static_cast<Dx12Device*>(d ? d->impl : nullptr), handle);
		}

		static Result d_setBufferViewRefSlots(Device* d, DescriptorHeapHandle heap, const BufferViewRefSlotSource& source) noexcept {
			return Dx12SetViewRefSlots(static_cast<Dx12Device*>(d ? d->impl : nullptr), heap, source);
		}

		static Result d_getRayTracingAccelerationStructureOperationPrebuildInfo(Device* d, const RayTracingRtasOperationInputs& inputs, RayTracingRtasPrebuildInfo* out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d ? d->impl : nullptr);
			if (!impl || !out) {
				RHI_FAIL(Result::InvalidArgument);
			}
			*out = {};
			if (!impl->pNativeDeviceRaytracing2) {
				RHI_FAIL(Result::Unsupported);
			}
			Dx12RtasInputStorage storage{};
			if (!Dx12FillRtasInputs(inputs, nullptr, storage)) {
				RHI_FAIL(Result::InvalidArgument);
			}
			D3D12_RTAS_OPERATION_PREBUILD_INFO info{};
			impl->pNativeDeviceRaytracing2->GetRTASOperationPrebuildInfo(&storage.inputs, &info);
			out->resultDataMaxSizeInBytes = info.ResultDataMaxSizeInBytes;
			out->scratchDataSizeInBytes = info.ScratchDataSizeInBytes;
			out->updateScratchDataSizeInBytes = info.ScratchDataSizeInBytes;
			return info.ScratchDataSizeInBytes != 0 || info.ResultDataMaxSizeInBytes != 0 ? Result::Ok : Result::Unsupported;
		}

		static_assert(sizeof(RayTracingOpacityMicromapHistogramEntry) == sizeof(D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY));
		static_assert(offsetof(RayTracingOpacityMicromapHistogramEntry, count) == offsetof(D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY, Count));
		static_assert(offsetof(RayTracingOpacityMicromapHistogramEntry, subdivisionLevel) == offsetof(D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY, SubdivisionLevel));
		static_assert(offsetof(RayTracingOpacityMicromapHistogramEntry, format) == offsetof(D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY, Format));
		static_assert(sizeof(PackedRayTracingOpacityMicromapDesc) == sizeof(D3D12_RAYTRACING_OPACITY_MICROMAP_DESC));
		static_assert(static_cast<uint32_t>(RayTracingOpacityMicromapFormat::OC1_2State) == D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT_OC1_2_STATE);
		static_assert(static_cast<uint32_t>(RayTracingOpacityMicromapFormat::OC1_4State) == D3D12_RAYTRACING_OPACITY_MICROMAP_FORMAT_OC1_4_STATE);
		static_assert(static_cast<int32_t>(RTOmmSpecialIndex_FullyTransparent) == D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_TRANSPARENT);
		static_assert(static_cast<int32_t>(RTOmmSpecialIndex_FullyOpaque) == D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_OPAQUE);
		static_assert(static_cast<int32_t>(RTOmmSpecialIndex_FullyUnknownTransparent) == D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_UNKNOWN_TRANSPARENT);
		static_assert(static_cast<int32_t>(RTOmmSpecialIndex_FullyUnknownOpaque) == D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX_FULLY_UNKNOWN_OPAQUE);
		static_assert(static_cast<int32_t>(RTOmmSpecialIndex_ClusterSkipOpacityMicromap) == D3D12_RAYTRACING_OPACITY_MICROMAP_SPECIAL_INDEX_CLUSTER_SKIP_OMM);
		static_assert(static_cast<uint32_t>(RTInstance_ForceOpacityMicromap2State) == D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OMM_2_STATE);
		static_assert(static_cast<uint32_t>(RTInstance_DisableOpacityMicromaps) == D3D12_RAYTRACING_INSTANCE_FLAG_DISABLE_OMMS);
		static_assert(static_cast<uint32_t>(RTCluster_AllowDisableOpacityMicromaps) == D3D12_RTAS_CLUSTER_OPERATION_CLAS_FLAG_ALLOW_DISABLE_OMMS);

		// D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS points at these, so they have to outlive the call.
		struct Dx12OmmInputsStorage {
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
			D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_DESC array{};
		};

		static bool Dx12FillOmmInputs(const RayTracingOpacityMicromapArrayInputs& src, Dx12OmmInputsStorage& out) noexcept {
			out = {};
			if (src.histogram.size == 0 || !src.histogram.data) return false;
			out.array.NumOmmHistogramEntries = static_cast<UINT>(src.histogram.size);
			out.array.pOmmHistogram = reinterpret_cast<const D3D12_RAYTRACING_OPACITY_MICROMAP_HISTOGRAM_ENTRY*>(src.histogram.data);
			out.inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_OPACITY_MICROMAP_ARRAY;
			// OMM arrays cannot be updated in place.
			out.inputs.Flags = Dx12AsBuildFlags(static_cast<RayTracingAccelerationStructureBuildFlags>(src.flags & ~RTASBuild_AllowUpdate));
			out.inputs.NumDescs = 1;
			out.inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			out.inputs.pOpacityMicromapArrayDesc = &out.array;
			return true;
		}

		static Result d_getOpacityMicromapArrayPrebuildInfo(Device* d, const RayTracingOpacityMicromapArrayInputs& inputs, AccelerationStructurePrebuildInfo* out) noexcept {
			auto* impl = static_cast<Dx12Device*>(d ? d->impl : nullptr);
			if (!impl || !impl->pNativeDevice || !out) {
				RHI_FAIL(Result::InvalidArgument);
			}
			*out = {};
			Dx12OmmInputsStorage storage{};
			if (!Dx12FillOmmInputs(inputs, storage)) {
				RHI_FAIL(Result::InvalidArgument);
			}
			// The runtime rejects null InputBuffer / PerOmmDescs even here. The spec (v1.44, prebuild info) allows dummy
			// non-zero addresses for the prebuild call, since they are inspected for null but never dereferenced.
			storage.array.InputBuffer = D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_BYTE_ALIGNMENT;
			storage.array.PerOmmDescs.StartAddress = D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_BYTE_ALIGNMENT;
			storage.array.PerOmmDescs.StrideInBytes = sizeof(D3D12_RAYTRACING_OPACITY_MICROMAP_DESC);
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO native{};
			impl->pNativeDevice->GetRaytracingAccelerationStructurePrebuildInfo(&storage.inputs, &native);
			out->resultDataMaxSizeInBytes = native.ResultDataMaxSizeInBytes;
			out->scratchDataSizeInBytes = native.ScratchDataSizeInBytes;
			out->updateScratchDataSizeInBytes = native.UpdateScratchDataSizeInBytes;
			// Zero means the runtime or driver rejected the inputs (or OMMs are unsupported: below raytracing tier 1.2).
			return native.ResultDataMaxSizeInBytes != 0 ? Result::Ok : Result::Unsupported;
		}

		static Result d_getRayTracingShaderGroupHandles(Device* d, PipelineHandle pipeline, uint32_t firstGroup, uint32_t groupCount, void* outData, uint32_t outDataBytes) noexcept {
			auto* impl = static_cast<Dx12Device*>(d ? d->impl : nullptr);
			if (!impl || !outData || (groupCount != 0 && outDataBytes < groupCount * D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES)) {
				RHI_FAIL(Result::InvalidArgument);
			}
			auto* p = impl->pipelines.get(pipeline);
			if (!p || !p->isRayTracing || !p->stateObjectProperties) {
				RHI_FAIL(Result::InvalidArgument);
			}
			if (firstGroup > p->rayTracingGroupExportNames.size() || groupCount > p->rayTracingGroupExportNames.size() - firstGroup) {
				RHI_FAIL(Result::InvalidArgument);
			}

			uint8_t* dst = static_cast<uint8_t*>(outData);
			for (uint32_t group = 0; group < groupCount; ++group) {
				const std::wstring& exportName = p->rayTracingGroupExportNames[firstGroup + group];
				void* identifier = p->stateObjectProperties->GetShaderIdentifier(exportName.c_str());
				if (!identifier) {
					RHI_FAIL(Result::InvalidArgument);
				}
				std::memcpy(dst + group * D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES, identifier, D3D12_SHADER_IDENTIFIER_SIZE_IN_BYTES);
			}
			return Result::Ok;
		}

		static Result d_setRayTracingPipelineStackSize(Device* d, PipelineHandle pipeline, uint64_t stackSizeBytes) noexcept {
			auto* impl = static_cast<Dx12Device*>(d ? d->impl : nullptr);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}
			auto* p = impl->pipelines.get(pipeline);
			if (!p || !p->isRayTracing || !p->stateObjectProperties) {
				RHI_FAIL(Result::InvalidArgument);
			}
			p->stateObjectProperties->SetPipelineStackSize(stackSizeBytes);
			return Result::Ok;
		}

		static void d_destroyAccelerationStructure(DeviceDeletionContext* d, AccelerationStructureHandle handle) noexcept {
			auto* impl = dx12_detail::Dev(d);
			if (impl) impl->accelerationStructures.free(handle);
		}

		static TimestampCalibration d_getTimestampCalibration(Device* d, QueueKind q) noexcept {
			auto* impl = static_cast<Dx12Device*>(d->impl);
			QueueHandle h = (q == QueueKind::Graphics) ? impl->gfxHandle : (q == QueueKind::Compute ? impl->compHandle : impl->copyHandle);
			auto* s = impl->queues.get(h);
			UINT64 freq = 0;
			if (s && s->pNativeQueue) s->pNativeQueue->GetTimestampFrequency(&freq);
			return { freq };
		}

		static CopyableFootprintsInfo d_getCopyableFootprints(
			Device* d,
			const FootprintRangeDesc& in,
			CopyableFootprint* out,
			uint32_t outCap) noexcept
		{
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl || !out || outCap == 0) {
				BreakIfDebugging();
				return {};
			}

			auto* T = impl->resources.get(in.texture);
			if (!T || !T->res) {
				BreakIfDebugging();
				return {};
			}
			const D3D12_RESOURCE_DESC desc = T->res->GetDesc();

			// Resource-wide properties
			const UINT mipLevels = desc.MipLevels;
			const UINT arrayLayers = (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? 1u : desc.DepthOrArraySize;

			// Plane count per DXGI format
			const UINT resPlaneCount = D3D12GetFormatPlaneCount(impl->pNativeDevice.Get(), desc.Format);

			// Clamp input range to resource
			const UINT firstMip = std::min<UINT>(in.firstMip, mipLevels ? mipLevels - 1u : 0u);
			const UINT mipCount = std::min<UINT>(in.mipCount, mipLevels - firstMip);
			const UINT firstArray = std::min<UINT>(in.firstArraySlice, arrayLayers ? arrayLayers - 1u : 0u);
			const UINT arrayCount = std::min<UINT>(in.arraySize, arrayLayers - firstArray);
			const UINT firstPlane = std::min<UINT>(in.firstPlane, resPlaneCount ? resPlaneCount - 1u : 0u);
			const UINT planeCount = std::min<UINT>(in.planeCount, resPlaneCount - firstPlane);

			if (mipCount == 0 || arrayCount == 0 || planeCount == 0) {
				BreakIfDebugging();
				return {};
			}

			const UINT totalSubs = mipCount * arrayCount * planeCount;
			if (outCap < totalSubs) {
				BreakIfDebugging();
				return {}; // TODO: partial?
			}
			std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> placed(totalSubs);
			std::vector<UINT>  numRows(totalSubs);
			std::vector<UINT64> rowSizes(totalSubs);
			UINT64 totalBytes = 0;

			// D3D12 subresource layout: Mip + Array*NumMips + Plane*NumMips*ArraySize. One native call lays out consecutive subresources,
			// so a range that skips mips or slices takes a call for each run it holds, one behind the other as a single call places them.
			UINT run = mipCount;
			if (mipCount == mipLevels) {
				run *= arrayCount;
				if (arrayCount == arrayLayers) run *= planeCount;
			}
			for (UINT done = 0; done < totalSubs; done += run) {
				const UINT slice = done / mipCount;
				const UINT firstSubresource =
					firstMip + (firstArray + slice % arrayCount) * mipLevels + (firstPlane + slice / arrayCount) * mipLevels * arrayLayers;
				totalBytes = (totalBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1) & ~UINT64(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
				UINT64 runBytes = 0;
				impl->pNativeDevice->GetCopyableFootprints(
					&desc,
					firstSubresource,
					run,
					in.baseOffset + totalBytes,
					placed.data() + done,
					numRows.data() + done,
					rowSizes.data() + done,
					&runBytes);
				if (runBytes == UINT64_MAX) {
					BreakIfDebugging();
					return {};
				}
				totalBytes += runBytes;
			}

			// Pack back into RHI-friendly structure
			for (UINT i = 0; i < totalSubs; ++i) {
				const auto& f = placed[i].Footprint;
				out[i].offset = placed[i].Offset;
				out[i].rowPitch = f.RowPitch;     // bytes
				out[i].height = f.Height;       // texel rows used for the copy
				out[i].width = f.Width;        // texels
				out[i].depth = f.Depth;        // slices for 3D (else 1)
			}

			return { totalSubs, totalBytes };
		}

		static Result d_getResourceAllocationInfo(
			const Device* d,
			const ResourceDesc* resources,
			uint32_t resourceCount,
			ResourceAllocationInfo* outInfos) noexcept
		{
			// Validate inputs
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl || !resources || resourceCount == 0 || !outInfos) {
				RHI_FAIL(Result::InvalidArgument);
			}
			// A query that fails gives every resource the size UINT64_MAX.
			std::fill_n(outInfos, resourceCount, ResourceAllocationInfo{ 0, 1, UINT64_MAX });
			// TODO: Should we store this elsewhere to avoid reallocating every call?
			std::vector<D3D12_RESOURCE_DESC1> descs;
			descs.resize(resourceCount);
			for (size_t i = 0; i < resourceCount; ++i) {
				switch (resources[i].type) {
				case ResourceType::Buffer:
					descs[i] = MakeBufferDesc1(resources[i].buffer.sizeBytes, ToDX(resources[i].resourceFlags));
					break;
				case ResourceType::Texture1D:
				case ResourceType::Texture2D:
				case ResourceType::Texture3D:
					descs[i] = MakeTexDesc1(resources[i]);
					break;
				default:
					RHI_FAIL(Result::InvalidArgument);
				}
			}
			// Out array
			std::vector<D3D12_RESOURCE_ALLOCATION_INFO1> dxInfos;
			dxInfos.resize(resourceCount);
			// A resource that lists castable formats is sized with them (GetResourceAllocationInfo3), as it is created.
			bool castable = false;
			for (size_t i = 0; i < resourceCount; ++i) castable = castable || resources[i].castableFormats.size != 0;
			Microsoft::WRL::ComPtr<ID3D12Device12> device12;
			uint64_t totalBytes = 0;
			if (castable && SUCCEEDED(impl->pNativeDevice.As(&device12))) {
				std::vector<UINT32> castableCounts(resourceCount);
				std::vector<std::vector<DXGI_FORMAT>> castableFormats(resourceCount);
				std::vector<const DXGI_FORMAT*> castableLists(resourceCount);
				for (size_t i = 0; i < resourceCount; ++i) {
					for (const auto format : resources[i].castableFormats) castableFormats[i].push_back(ToDxgi(format));
					castableCounts[i] = static_cast<UINT32>(castableFormats[i].size());
					castableLists[i] = castableFormats[i].empty() ? nullptr : castableFormats[i].data();
				}
				totalBytes = device12->GetResourceAllocationInfo3(0, resourceCount, descs.data(), castableCounts.data(), castableLists.data(),
					dxInfos.data()).SizeInBytes;
			}
			else {
				totalBytes = impl->pNativeDevice->GetResourceAllocationInfo2(0, resourceCount, descs.data(), dxInfos.data()).SizeInBytes;
			}
			if (totalBytes == UINT64_MAX) return Result::InvalidArgument;
			// Pack back
			bool packs = false;
			for (size_t i = 0; i < resourceCount; ++i) {
				outInfos[i].offset = dxInfos[i].Offset;
				outInfos[i].alignment = dxInfos[i].Alignment;
				outInfos[i].sizeInBytes = dxInfos[i].SizeInBytes;
				// A packed buffer takes its own bytes at a 512-byte start, not 64 KiB (Dx12Packs).
				if (impl->packSmallBuffers && Dx12Packs(resources[i])) {
					packs = true;
					outInfos[i].alignment = kPackedBufferAlignment;
					outInfos[i].sizeInBytes = (resources[i].buffer.sizeBytes + kPackedBufferAlignment - 1) & ~(kPackedBufferAlignment - 1);
				}
			}
			// The offsets of a set laid out one after another, at the alignments above.
			if (packs) {
				uint64_t end = 0;
				for (size_t i = 0; i < resourceCount; ++i) {
					const uint64_t a = outInfos[i].alignment ? outInfos[i].alignment : 1;
					outInfos[i].offset = (end + a - 1) / a * a;
					end = outInfos[i].offset + outInfos[i].sizeInBytes;
				}
			}
			return Result::Ok;
		}

		static Result d_setResidencyPriority(
			const Device* d,
			const Span<PageableRef> objects,
			ResidencyPriority priority) noexcept
		{
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl || !impl->pNativeDevice) {
				RHI_FAIL(Result::InvalidArgument);
			}

			if (objects.size == 0) return Result::Ok;

			std::vector<ID3D12Pageable*> pageables;
			pageables.reserve(objects.size);

			std::vector<D3D12_RESIDENCY_PRIORITY> priorities;
			priorities.resize(objects.size, ToDX(priority));

			for (uint32_t i = 0; i < objects.size; ++i)
			{
				const PageableRef& o = objects.data[i];
				ID3D12Pageable* native = nullptr;

				switch (o.kind)
				{
				case PageableKind::Resource:
				{
					auto* R = impl->resources.get(o.resource);
					if (!R || !R->res) {
						RHI_FAIL(Result::InvalidArgument);
					}
					// A packed buffer's memory is its heap's, whose priority is the heap's own.
					if (R->packed)
						continue;
					native = R->res.Get(); // ID3D12Resource* -> ID3D12Pageable*
				} break;

				case PageableKind::Heap:
				{
					auto* H = impl->heaps.get(o.heap);
					if (!H || !H->heap) {
						RHI_FAIL(Result::InvalidArgument);
					}
					native = H->heap.Get(); // ID3D12Heap* -> ID3D12Pageable*
				} break;

				case PageableKind::DescriptorHeap:
				{
					auto* DH = impl->descHeaps.get(o.descHeap);
					if (!DH || !DH->heap) {
						RHI_FAIL(Result::InvalidArgument);
					}
					native = DH->heap.Get(); // ID3D12DescriptorHeap* -> ID3D12Pageable*
				} break;

				case PageableKind::QueryPool:
				{
					auto* QH = impl->queryPools.get(o.queryPool);
					if (!QH || !QH->heap) {
						RHI_FAIL(Result::InvalidArgument);
					}
					native = QH->heap.Get(); // ID3D12QueryHeap* -> ID3D12Pageable*
				} break;

				case PageableKind::Pipeline:
				{
					auto* P = impl->pipelines.get(o.pipeline);
					if (!P || !P->pso) {
						RHI_FAIL(Result::InvalidArgument);
					}
					native = P->pso.Get(); // ID3D12PipelineState* -> ID3D12Pageable*
				} break;

				default:
					RHI_FAIL(Result::InvalidArgument);
				}

				// Defensive (should never happen if the above is correct)
				if (!native) {
					RHI_FAIL(Result::InvalidArgument);
				}

				pageables.push_back(native);
			}

			const HRESULT hr = impl->pNativeDevice->SetResidencyPriority(
				static_cast<UINT>(pageables.size()),
				pageables.data(),
				priorities.data());

			if (FAILED(hr)) return ToRHI(hr);
			return Result::Ok;
		}

		static void Dx12CopyTimelineRecordSource(char* dst, size_t dstSize, const char* src) noexcept {
			if (!dst || dstSize == 0) {
				return;
			}
			dst[0] = '\0';
			if (!src) {
				return;
			}
			const size_t srcLen = std::strlen(src);
			const size_t copyLen = (std::min)(srcLen, dstSize - 1);
			std::memcpy(dst, src, copyLen);
			dst[copyLen] = '\0';
		}

		static void Dx12RecordTimelineSignal(
			Dx12Timeline& timeline,
			const Queue& queue,
			uint64_t value,
			uint64_t completedBefore,
			uint32_t commandListCount,
			const char* source) noexcept {
			Dx12Timeline::SignalRecord record{};
			record.value = value;
			record.completedBefore = completedBefore;
			record.queueHandleIndex = queue.GetQueueHandle().index;
			record.queueHandleGeneration = queue.GetQueueHandle().generation;
			record.queueKind = static_cast<uint32_t>(queue.GetKind());
			record.commandListCount = commandListCount;
			Dx12CopyTimelineRecordSource(record.source, sizeof(record.source), source);
			{
				const std::lock_guard lock(*timeline.historyMutex);
				timeline.recentSignals.push_back(record);
				while (timeline.recentSignals.size() > 32) {
					timeline.recentSignals.pop_front();
				}
			}
			timeline.RaiseSubmittedSignal(value);
		}

		/** @brief Hang mode: the queue waits on or signals the timeline in its next submission, noted for the check at its destruction. */
		static void Dx12NoteTimelineQueueRef(Dx12Device* dev, Dx12QueueState* qs, Dx12Timeline& timeline, uint64_t value, bool wait) noexcept {
			// Hang mode only (with the crash markers): it takes a lock at every wait and signal.
			if (!dev || !qs || !qs->hasProgress || !dev->crashMarkers.enabled)
				return;
			auto* progress = dev->timelines.get(qs->progress);
			if (!progress || !progress->fence)
				return;
			try {
				const std::lock_guard lock(g_dx12TimelineRefMutex);
				const uint64_t after = qs->progressSubmitted + 1;
				for (auto& ref : timeline.queueRefs)
					if (ref.queue == qs->pNativeQueue.Get() && ref.wait == wait) {
						ref.progressValue = (std::max)(ref.progressValue, after);
						ref.value = (std::max)(ref.value, value);
						return;
					}
				timeline.queueRefs.push_back({ qs->pNativeQueue.Get(), progress->fence.Get(), after, value, wait });
			} catch (...) {
			}
		}

		static void Dx12RecordTimelineWait(
			Dx12Timeline& timeline,
			const Queue& queue,
			uint64_t value,
			uint64_t completedBefore,
			const char* source) noexcept {
			Dx12Timeline::WaitRecord record{};
			record.value = value;
			record.completedBefore = completedBefore;
			record.queueHandleIndex = queue.GetQueueHandle().index;
			record.queueHandleGeneration = queue.GetQueueHandle().generation;
			record.queueKind = static_cast<uint32_t>(queue.GetKind());
			Dx12CopyTimelineRecordSource(record.source, sizeof(record.source), source);
			const std::lock_guard lock(*timeline.historyMutex);
			timeline.recentWaits.push_back(record);
			while (timeline.recentWaits.size() > 32) {
				timeline.recentWaits.pop_front();
			}
		}

		// The timelines whose history was logged since the device was removed. Cleared with the DRED report's state for a new device.
		static std::mutex g_dx12RemovalLogMutex;
		static std::unordered_set<uint64_t> g_dx12RemovalLogged;

		static void Dx12ForgetRemovalLogs() noexcept {
			const std::lock_guard lock(g_dx12RemovalLogMutex);
			g_dx12RemovalLogged.clear();
		}

		static bool Dx12FirstRemovalLog(const TimelineHandle a_handle) noexcept {
			try {
				const std::lock_guard lock(g_dx12RemovalLogMutex);
				return g_dx12RemovalLogged.insert(uint64_t(a_handle.generation) << 32 | a_handle.index).second;
			} catch (...) {
				return true;
			}
		}

		static void Dx12LogTimelineHistory(const char* context, const TimelineHandle handle, const Dx12Timeline& timeline, uint64_t completedValue) noexcept {
			// Every read of a removed device's fences lands here, from every thread that polls one: each timeline is logged once.
			if (completedValue == UINT64_MAX && !Dx12FirstRemovalLog(handle)) {
				LogDredData();
				return;
			}
			// Copied, so a queue noting a wait does not stand behind the log.
			std::deque<Dx12Timeline::SignalRecord> recentSignals;
			std::deque<Dx12Timeline::WaitRecord> recentWaits;
			{
				const std::lock_guard lock(*timeline.historyMutex);
				recentSignals = timeline.recentSignals;
				recentWaits = timeline.recentWaits;
			}
			spdlog::critical(
				"DX12 timeline diagnostics [{}]: timeline(index={}, gen={}, name='{}') completed={} lastSubmittedSignal={} recentSignals={} recentWaits={}",
				context ? context : "",
				handle.index,
				handle.generation,
				timeline.debugName,
				completedValue,
				timeline.SubmittedSignal(),
				recentSignals.size(),
				recentWaits.size());
			for (const auto& signal : recentSignals) {
				spdlog::critical(
					"  recent signal: source={} value={} completedBefore={} queueHandle(index={}, gen={}) queueKind={} commandLists={}",
					signal.source,
					signal.value,
					signal.completedBefore,
					signal.queueHandleIndex,
					signal.queueHandleGeneration,
					signal.queueKind,
					signal.commandListCount);
			}
			for (const auto& wait : recentWaits) {
				spdlog::critical(
					"  recent wait: source={} value={} completedBefore={} queueHandle(index={}, gen={}) queueKind={}",
					wait.source,
					wait.value,
					wait.completedBefore,
					wait.queueHandleIndex,
					wait.queueHandleGeneration,
					wait.queueKind);
			}
			LogDredData();
			spdlog::default_logger()->flush();
		}

		// ---------------- Queue vtable funcs ----------------
#if BASICRHI_ENABLE_TRACY_GPU_PROFILING
		static void Dx12EmitSubmittedTracyGpuZones(Dx12CommandList& list) {
			if (list.tracyGpuZoneEventsSubmitted || list.tracyGpuZoneEvents.empty()) {
				return;
			}
			for (const auto& event : list.tracyGpuZoneEvents) {
				auto* context = static_cast<tracy::D3D12QueueCtx*>(event.context);
				if (!context) {
					continue;
				}
				if (event.begin) {
					const uint64_t sourceLocation = tracy::Profiler::AllocSourceLocation(
						0,
						"BasicRHI",
						sizeof("BasicRHI") - 1,
						"GPU",
						sizeof("GPU") - 1,
						event.name.data(),
						event.name.size());
					auto* item = tracy::Profiler::QueueSerial();
					tracy::MemWrite(&item->hdr.type, tracy::QueueType::GpuZoneBeginAllocSrcLocSerial);
					tracy::MemWrite(&item->gpuZoneBegin.cpuTime, tracy::Profiler::GetTime());
					tracy::MemWrite(&item->gpuZoneBegin.srcloc, sourceLocation);
					tracy::MemWrite(&item->gpuZoneBegin.thread, uint32_t{ 0 });
					tracy::MemWrite(&item->gpuZoneBegin.queryId, static_cast<uint16_t>(event.queryId));
					tracy::MemWrite(&item->gpuZoneBegin.context, static_cast<uint8_t>(context->GetId()));
					tracy::Profiler::QueueSerialFinish();
				}
				else {
					auto* item = tracy::Profiler::QueueSerial();
					tracy::MemWrite(&item->hdr.type, tracy::QueueType::GpuZoneEndSerial);
					tracy::MemWrite(&item->gpuZoneEnd.cpuTime, tracy::Profiler::GetTime());
					tracy::MemWrite(&item->gpuZoneEnd.thread, uint32_t{ 0 });
					tracy::MemWrite(&item->gpuZoneEnd.queryId, static_cast<uint16_t>(event.queryId));
					tracy::MemWrite(&item->gpuZoneEnd.context, static_cast<uint8_t>(context->GetId()));
					tracy::Profiler::QueueSerialFinish();
				}
			}
			list.tracyGpuZoneEventsSubmitted = true;
		}
#endif

		/** @brief Copies the first words of an indirect command's arguments when its buffer is CPU-visible (upload, GPU upload, readback). */
		static void Dx12ReadIndirectWords(Dx12CommandList::IndirectRecord& a_record) noexcept {
			a_record.wordCount = 0;
			D3D12_HEAP_PROPERTIES heap{};
			D3D12_HEAP_FLAGS flags{};
			if (!a_record.argument || FAILED(a_record.argument->GetHeapProperties(&heap, &flags)) ||
				!(heap.Type == D3D12_HEAP_TYPE_UPLOAD || heap.Type == D3D12_HEAP_TYPE_GPU_UPLOAD || heap.Type == D3D12_HEAP_TYPE_READBACK))
				return;
			void* mapped = nullptr;
			if (FAILED(a_record.argument->Map(0, nullptr, &mapped)) || !mapped)
				return;
			const uint32_t count = (std::min)(a_record.commandBytes / 4u, static_cast<uint32_t>(a_record.words.size()));
			std::memcpy(a_record.words.data(), static_cast<const uint8_t*>(mapped) + a_record.offset, count * 4u);
			a_record.wordCount = static_cast<uint8_t>(count);
			const D3D12_RANGE none{ 0, 0 };
			a_record.argument->Unmap(0, &none);
		}

		/** @brief One indirect command of a submit log entry, with the words its submission read. */
		static void Dx12LogIndirectRecord(const Dx12CommandList::IndirectRecord& a_record) noexcept {
			std::string words = a_record.wordCount ? "" : "not CPU-visible";
			for (uint32_t w = 0; w < a_record.wordCount; ++w)
				words += std::format("{}{}", w ? " " : "", a_record.words[w]);
			// The same words read again now, from the buffer itself: a difference means the host rewrote them after the submission.
			Dx12CommandList::IndirectRecord now = a_record;
			Dx12ReadIndirectWords(now);
			std::string current = now.wordCount ? "" : "unreadable";
			for (uint32_t w = 0; w < now.wordCount; ++w)
				current += std::format("{}{}", w ? " " : "", now.words[w]);
			const bool changed = now.wordCount != a_record.wordCount || now.words != a_record.words;
			spdlog::critical("  '{}' resource {} offset {} max count {}{}: {}; now {}{}", a_record.label, static_cast<const void*>(a_record.argument.Get()), a_record.offset,
				a_record.maxCount, a_record.counted ? " (counted)" : "", words, current, changed ? " (CHANGED since the submission)" : "");
		}

		/**
		 * @brief For a stall or a lost device: each queue's logged indirect commands (BASICRHI_DX12_SUBMIT_LOG=1). With a_unfinishedOnly,
		 * those of the first three submissions the queue has not finished, which a stuck queue runs. Otherwise every logged command
		 * whose first words reach 2^24 (counts past any real work), since a removed device reports no progress, and those of the
		 * passes the crash markers found unfinished.
		 */
		static void Dx12KeptReportList(Dx12Device* a_dev, Dx12CommandList& a_list, int a_queue) noexcept;

		/**
		 * @brief For a stall report: the indirect commands of a stuck submission whose buffers the CPU cannot read, copied on a copy
		 * queue (idle while the graphics queue is stuck) into a readback buffer. Logs each command's count and the largest of each
		 * argument word over its commands, so a count or instance number past any real work shows. Waits at most a second.
		 */
		static void Dx12ReadBackIndirects(Dx12Device* impl, const std::vector<Dx12CommandList::IndirectRecord>& a_records) noexcept {
			try {
				constexpr uint64_t kMaxArgumentBytes = 64 * 1024;
				struct Item { const Dx12CommandList::IndirectRecord* record; uint64_t argumentAt, argumentBytes, countAt; };
				std::vector<Item> items;
				uint64_t total = 0;
				for (const auto& record : a_records) {
					if (record.wordCount || !record.argument || !record.maxCount) continue;
					const uint64_t bytes = (std::min)(uint64_t(record.stride) * (record.maxCount - 1) + record.commandBytes, kMaxArgumentBytes);
					Item item{ &record, total, bytes, UINT64_MAX };
					total += (bytes + 255) & ~uint64_t(255);
					if (record.count) {
						item.countAt = total;
						total += 256;
					}
					items.push_back(item);
				}
				if (items.empty()) return;
				ID3D12CommandQueue* copyQueue = nullptr;
				for (const auto& slot : impl->queues.slots)
					if (slot.alive && slot.obj.pNativeQueue && slot.obj.pNativeQueue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_COPY) {
						copyQueue = slot.obj.pNativeQueue.Get();
						break;
					}
				if (!copyQueue) {
					spdlog::critical("DX12 stall readback: no copy queue");
					return;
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
					spdlog::critical("DX12 stall readback: the copy could not be set up");
					return;
				}
				for (const auto& item : items) {
					list->CopyBufferRegion(readback.Get(), item.argumentAt, item.record->argument.Get(), item.record->offset, item.argumentBytes);
					if (item.countAt != UINT64_MAX) list->CopyBufferRegion(readback.Get(), item.countAt, item.record->count.Get(), item.record->countOffset, 4);
				}
				if (FAILED(list->Close())) {
					spdlog::critical("DX12 stall readback: the copy list did not close");
					return;
				}
				std::vector<Microsoft::WRL::ComPtr<IUnknown>> used{ readback, allocator, list };
				for (const auto& item : items) {
					used.push_back(item.record->argument);
					if (item.record->count) used.push_back(item.record->count);
				}
				ID3D12CommandList* lists[] = { list.Get() };
				notes::NativeSubmit(QueueKind::Copy, "stall readback");
				copyQueue->ExecuteCommandLists(1, lists);
				copyQueue->Signal(fence.Get(), 1);
				const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
				while (fence->GetCompletedValue() < 1 && std::chrono::steady_clock::now() < until) std::this_thread::sleep_for(std::chrono::milliseconds(5));
				if (fence->GetCompletedValue() < 1) {
					spdlog::critical("DX12 stall readback: the copy queue did not finish in a second");
					impl->lateCopies.Keep(fence, std::move(used));
					return;
				}
				void* mapped = nullptr;
				const D3D12_RANGE all{ 0, static_cast<SIZE_T>(total) };
				if (FAILED(readback->Map(0, &all, &mapped)) || !mapped) return;
				const auto* bytes = static_cast<const uint8_t*>(mapped);
				for (const auto& item : items) {
					const auto& record = *item.record;
					uint32_t count = record.maxCount;
					if (item.countAt != UINT64_MAX) std::memcpy(&count, bytes + item.countAt, 4);
					const uint32_t read = (std::min)(count, record.maxCount);
					const uint32_t words = (std::min)(record.commandBytes / 4u, 8u);
					std::array<uint32_t, 8> largest{};
					uint32_t at = 0;  // the command with the largest second word (instances or groups y)
					for (uint32_t c = 0; c < read; ++c) {
						const uint64_t offset = uint64_t(c) * record.stride;
						if (offset + words * 4u > item.argumentBytes) break;
						for (uint32_t w = 0; w < words; ++w) {
							uint32_t v;
							std::memcpy(&v, bytes + item.argumentAt + offset + w * 4u, 4);
							if (w == 1 && v > largest[1]) at = c;
							largest[w] = (std::max)(largest[w], v);
						}
					}
					std::string text;
					for (uint32_t w = 0; w < words; ++w) text += std::format("{}{}", w ? " " : "", largest[w]);
					spdlog::critical("  GPU readback '{}': count {}{} of max {}; largest words {} (second word largest at command {})", record.label, count,
						item.countAt != UINT64_MAX ? "" : " (no count buffer)", record.maxCount, text, at);
				}
				const D3D12_RANGE none{ 0, 0 };
				readback->Unmap(0, &none);
			} catch (...) {
			}
		}

		static void Dx12LogQueueIndirects(Dx12Device* impl, bool a_unfinishedOnly) noexcept {
			if (!impl || !Dx12SubmitLogEnabled())
				return;
			try {
				std::shared_lock queueLock(impl->queues.mutex);
				for (uint32_t q = 0; q < impl->queues.slots.size(); ++q) {
					const auto& queue = impl->queues.slots[q];
					if (!queue.alive || !queue.obj.submitLog || queue.obj.submitLog->count == 0)
						continue;
					// Under the queue's lock, which q_submit holds while it writes the log; skipped while a submission holds it.
					std::unique_lock submitLock(*queue.obj.progressMutex, std::try_to_lock);
					if (!submitLock.owns_lock())
						continue;
					const auto& log = *queue.obj.submitLog;
					const uint64_t first = log.count > Dx12SubmitLog::kEntries ? log.count - Dx12SubmitLog::kEntries : 0;
					uint64_t done = 0;
					if (queue.obj.hasProgress && queue.obj.progress.index < impl->timelines.slots.size() && impl->timelines.slots[queue.obj.progress.index].alive)
						if (const auto& fence = impl->timelines.slots[queue.obj.progress.index].obj.fence) done = fence->GetCompletedValue();
					uint32_t shown = 0;
					for (uint64_t seq = first; seq < log.count; ++seq) {
						const auto& e = log.entries[seq % Dx12SubmitLog::kEntries];
						if (a_unfinishedOnly) {
							if (shown >= 3 || !e.progress || e.progress <= done)
								continue;
							++shown;
							spdlog::critical("DX12 queue {}: submission #{} is not done (queue progress {} of {}); its {} indirect commands, with the words it read:", q,
								e.seq, done, e.progress, e.indirects.size());
							for (const auto& record : e.indirects)
								Dx12LogIndirectRecord(record);
							Dx12ReadBackIndirects(impl, e.indirects);
							if (Dx12KeptListCheckMode() > 0)
								for (auto* list : e.commandLists)
									if (list && list->submitsSinceReset > 1)
										Dx12KeptReportList(impl, *list, static_cast<int>(q));
							continue;
						}
						// A lost device reports no progress: the kept list check reports the lists of the queue's last three submissions.
						if (Dx12KeptListCheckMode() > 0 && seq + 3 >= log.count)
							for (auto* list : e.commandLists)
								if (list && list->submitsSinceReset > 1)
									Dx12KeptReportList(impl, *list, static_cast<int>(q));
						for (const auto& record : e.indirects) {
							bool large = false;
							for (uint32_t w = 0; w < (std::min)(static_cast<uint32_t>(record.wordCount), 4u); ++w)
								large = large || record.words[w] >= (1u << 24);
							// Or, in the queue's last four submissions, words the host rewrote since the submission (read again now).
							bool changed = false;
							if (seq + 4 >= log.count) {
								Dx12CommandList::IndirectRecord now = record;
								Dx12ReadIndirectWords(now);
								changed = now.wordCount == record.wordCount && now.words != record.words;
							}
							const bool stopped = std::ranges::find(g_stoppedPasses, record.label) != g_stoppedPasses.end();
							if (!large && !changed && !stopped)
								continue;
							spdlog::critical("DX12 queue {} submission #{}: an indirect command {}:", q, e.seq,
								large ? "with large words" : changed ? "with changed words" : "of a pass that stopped");
							Dx12LogIndirectRecord(record);
						}
					}
				}
			} catch (...) {
			}
		}

		static void Dx12LogQueueIndirectsForReport(Dx12Device* impl) noexcept { Dx12LogQueueIndirects(impl, false); }

		static QueueProgress q_progress(const Queue* q) noexcept {
			auto* qs = dx12_detail::QState(const_cast<Queue*>(q));
			if (!qs || !qs->dev) return {};
			if (!qs->progressSeen->made.load(std::memory_order_acquire)) return {};
			QueueProgress progress{};
			progress.timeline = Timeline{ qs->progress };
			progress.timeline.impl = qs->dev;
			progress.timeline.vt = &g_tlvt;
			progress.submitted = qs->progressSeen->submitted.load(std::memory_order_acquire);
			return progress;
		}

		/**
		 * @brief Waits on the CPU until some queue has been given each signal a_waits names. A GPU wait for a value nobody has submitted
		 * yet blocks the queue, and when that signal comes later on the same queue (another thread's submission), nothing runs again.
		 * Only timelines BasicRHI's queues signal: a shared fence another API signals is skipped. Gives up after 2 s, logged with the
		 * waiting submission's lists and their passes (debug labels), since the queue may never run again.
		 */
		static void Dx12WaitForSubmittedSignals(Dx12Device* a_dev, const SubmitDesc& a_submit, Span<CommandList> a_lists) noexcept {
			for (const auto& w : a_submit.waits) {
				const auto* TL = a_dev->timelines.get(w.t);
				if (!TL)
					continue;
				const auto submitted = [&] { return TL->SubmittedSignal(); };
				if (submitted() >= w.value)
					continue;
				{
					const std::lock_guard lock(*TL->historyMutex);
					if (TL->recentSignals.empty())
						continue;
				}
				const auto start = std::chrono::steady_clock::now();
				while (submitted() < w.value && std::chrono::steady_clock::now() - start < std::chrono::seconds(2))
					std::this_thread::sleep_for(std::chrono::microseconds(50));
				const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
				static std::atomic<uint32_t> reports{ 0 };
				if (submitted() < w.value) {
					std::string lists;
					try {
						for (uint32_t i = 0; i < a_lists.size && i < 4; ++i) {
							const auto* list = dx12_detail::CL(&a_lists.data[i]);
							if (!list)
								continue;
							lists += std::format("{}'{}'", lists.empty() ? "" : ", ", list->debugName);
							if (!list->labels.empty())
								lists += std::format(" (passes '{}' to '{}')", list->labels.front(), list->labels.back());
						}
					} catch (...) {
					}
					spdlog::critical("q_submit: timeline '{}' value {} was still not submitted after {:.0f} ms (last submitted {}); waiting on the GPU anyway, "
						"which stops this queue until another submits it. Thread {}, {} lists: {}",
						TL->debugName, w.value, ms, submitted(), GetCurrentThreadId(), a_lists.size, lists);
					spdlog::default_logger()->flush();
				} else if (ms >= 1.0 && reports.fetch_add(1, std::memory_order_relaxed) < 32)
					spdlog::warn("q_submit: waited {:.2f} ms for timeline '{}' value {} to be submitted before waiting on it (logged 32 times)",
						ms, TL->debugName, w.value);
			}
		}

		/**
		 * @brief BASICRHI_LIST_LIFETIME: 0 off, 1 log each list submitted again, or its allocator reset, before its last submission
		 * completed, 2 log and end the process. D3D12 allows neither.
		 */
		static int Dx12ListLifetimeMode() noexcept {
			static const int mode = [] {
				char value[16]{};
				const DWORD n = GetEnvironmentVariableA("BASICRHI_LIST_LIFETIME", value, sizeof(value));
				return n && n < sizeof(value) ? std::atoi(value) : 0;
			}();
			return mode;
		}

		/** @brief Whether the list's last submission is still pending. Writes the completed value to a_completed. */
		static bool Dx12ListPending(const Dx12CommandList& a_list, uint64_t& a_completed) noexcept {
			a_completed = 0;
			if (!a_list.lastSubmitFence || !a_list.lastSubmitValue)
				return false;
			a_completed = a_list.lastSubmitFence->GetCompletedValue();
			return a_completed != UINT64_MAX && a_completed < a_list.lastSubmitValue;
		}

		static std::string Dx12DescribeAddress(void* a_address) noexcept;

		/** @brief Logs a list lifetime violation (BASICRHI_LIST_LIFETIME): the list, its passes (debug labels) and both fence values. */
		static void Dx12ListLifetimeViolation(const char* a_what, const Dx12CommandList& a_list, uint64_t a_completed, int a_queueKind, bool a_fatal = true) noexcept {
			static std::atomic<uint64_t> count{ 0 };
			const uint64_t n = count.fetch_add(1, std::memory_order_relaxed) + 1;
			if (n <= 256 || (n & (n - 1)) == 0) {
				std::string passes;
				try {
					for (size_t i = 0; i < a_list.labels.size() && i < 8; ++i)
						passes += std::format("{}'{}'", i ? ", " : "", a_list.labels[i]);
					if (a_list.labels.size() > 8)
						passes += std::format(" and {} more", a_list.labels.size() - 8);
				} catch (...) {
				}
				spdlog::critical("BasicRHI list lifetime #{}: {}: list '{}' (submitted {} times) last submitted on queue kind {} with signal {}, "
								 "that fence has completed {}{}; passes: {}",
					n, a_what, a_list.debugName, a_list.submitCount, a_list.lastSubmitQueueKind, a_list.lastSubmitValue, a_completed,
					a_queueKind >= 0 ? std::format(", now on queue kind {}", a_queueKind) : std::string{}, passes.empty() ? "none" : passes);
				if (n <= 32) {
					std::array<void*, 24> stack{};
					const USHORT depth = CaptureStackBackTrace(1, static_cast<DWORD>(stack.size()), stack.data(), nullptr);
					for (USHORT i = 0; i < depth; ++i)
						spdlog::critical("BasicRHI list lifetime #{}:   #{} {}", n, i, Dx12DescribeAddress(stack[i]));
				}
				spdlog::default_logger()->flush();
			}
			if (a_fatal && Dx12ListLifetimeMode() >= 2) {
				spdlog::critical("BasicRHI list lifetime: BASICRHI_LIST_LIFETIME=2 ends the process");
				spdlog::default_logger()->flush();
				std::abort();
			}
		}

		static const char* Dx12LabelName(const Dx12CommandList& l, uint32_t a_label) noexcept;

		/**
		 * @brief BASICRHI_KEPT_LIST_CHECK, for a stall or a lost device: what a list of an unfinished submission baked in, checked against the
		 * events since it was closed (see Dx12KeptCheckState). Each change is logged with the list, the pass (label) that named the
		 * resource or slot, and what changed. Nothing is checked at submission, which would change the submission thread's timing.
		 */
		static void Dx12KeptReportList(Dx12Device* a_dev, Dx12CommandList& a_list, int a_queue) noexcept {
			auto& check = Dx12KeptCheck();
			const uint64_t since = a_list.keptCloseSeq;
			const uint64_t lastChecked = since;
			uint32_t changes = 0;
			const auto report = [&](const std::string& a_what) {
				if (++changes <= 64)
					spdlog::critical("BasicRHI kept list check: queue {} list '{}' (submitted {} times since its reset, closed at event {}): {}", a_queue,
						a_list.debugName, a_list.submitsSinceReset, since, a_what);
			};
			const bool resourcesMoved = check.resourceSeq.load(std::memory_order_acquire) > lastChecked;
			const bool slotsMoved = check.slotSeq.load(std::memory_order_acquire) > lastChecked;
			static const std::vector<Dx12CommandList::KeptResource> noResources;
			static const std::vector<Dx12CommandList::KeptSlot> noSlots;
			const auto& resources = resourcesMoved ? a_list.keptResources : noResources;
			const auto& slots = slotsMoved ? a_list.keptSlots : noSlots;
			try {
				for (const auto& kept : resources) {
					const char* pass = Dx12LabelName(a_list, kept.label);
					auto* resource = a_dev->resources.get(kept.handle);
					if (!resource || !resource->res) {
						std::string name = "(not in the log)";
						uint64_t at = 0;
						{
							std::lock_guard lock(check.mutex);
							for (auto it = check.freed.rbegin(); it != check.freed.rend(); ++it)
								if (it->handle.index == kept.handle.index && it->handle.generation == kept.handle.generation) {
									name = it->name;
									at = it->seq;
									break;
								}
						}
						if (at == 0 || at > lastChecked)
							report(std::format("{} of pass '{}': resource {} ({}, {}) '{}' was freed at event {}; heap {} [{}, {})", kept.use, pass,
								static_cast<const void*>(kept.res), kept.handle.index, kept.handle.generation, name, at, static_cast<const void*>(kept.heap),
								kept.offset, kept.offset + kept.size));
						continue;
					}
					if (resource->res.Get() != kept.res) {
						report(std::format("{} of pass '{}': handle ({}, {}) named {} at record time and names {} '{}' now", kept.use, pass, kept.handle.index,
							kept.handle.generation, static_cast<const void*>(kept.res), static_cast<const void*>(resource->res.Get()), Dx12KeptResourceName(*resource)));
						continue;
					}
					// Another resource placed over its bytes is not reported: frame placement shares bytes between resources whose uses do
					// not overlap in the frame, which this layer cannot see. A resource moved or freed shows above as freed or renamed.
				}
				for (const auto& kept : slots) {
					const char* pass = Dx12LabelName(a_list, kept.label);
					Dx12KeptCheckState::Slot slot{};
					{
						std::lock_guard lock(check.mutex);
						const auto found = check.slots.find(kept.cpu);
						if (found == check.slots.end())
							continue;
						slot = found->second;
					}
					if (slot.seq <= lastChecked)
						continue;
					// The resources may be gone: named from the logs, never through the pointers.
					const auto nameOf = [&](ID3D12Resource* a_res) -> std::string {
						if (!a_res)
							return "(null)";
						std::lock_guard lock(check.mutex);
						for (auto it = check.placements.rbegin(); it != check.placements.rend(); ++it)
							if (it->res == a_res)
								return it->name;
						for (auto it = check.freed.rbegin(); it != check.freed.rend(); ++it)
							if (it->res == a_res)
								return it->name + " (freed)";
						return "(committed or not in the log)";
					};
					report(std::format("{} slot {} of pass '{}': written again ({}) at event {}, now {} '{}'", kept.use, kept.index, pass, slot.kind, slot.seq,
						static_cast<const void*>(slot.res), nameOf(slot.res)));
				}
			} catch (...) {
			}
			spdlog::critical("BasicRHI kept list check: queue {} list '{}' (submitted {} times since its reset): {} resources and {} slots baked, {} changed since "
				"it was closed", a_queue, a_list.debugName, a_list.submitsSinceReset, a_list.keptResources.size(), a_list.keptSlots.size(), changes);
		}

		/**
		 * @brief Whether a list has to begin an ExecuteCommandLists call of its own instead of following the recording a_behind in one,
		 * and notes what it runs behind.
		 *
		 * D3D12 lets a closed list run again in any call. NVIDIA's driver (seen on 621.47) stops the queue for good when such a list
		 * runs in one call with other lists behind another list than the last time, once the driver has swapped a pipeline for a version
		 * it recompiled in the background (ID3D12Device6::SetBackgroundProcessingMode). The queue then waits at the first command of the
		 * list, with the GPU idle and no device removal. So a list that ran before stays in the call only behind the same recording.
		 */
		static bool Dx12StartsNewCall(Dx12CommandList& a_list, uint64_t a_behind) noexcept {
			const bool begins = a_list.executed && a_list.ranBehind != a_behind;
			a_list.executed = true;
			a_list.ranBehind = begins ? 0 : a_behind;
			return begins;
		}

		/** @brief Whether a queue may signal the value: above every value submitted for the timeline, and a_above. Logs one that is not. */
		static bool Dx12SignalRises(const char* a_who, const TimelinePoint& a_point, const Dx12Timeline& a_timeline, uint64_t a_above = 0) noexcept {
			const uint64_t last = (std::max)(a_timeline.SubmittedSignal(), a_above);
			if (a_point.value > last)
				return true;
			spdlog::error("{} refused: the signal of timeline(index={}, gen={}, name='{}') to {} is not above its last submitted signal {}", a_who, a_point.t.index,
				a_point.t.generation, a_timeline.debugName, a_point.value, last);
			BreakIfDebugging();
			return false;
		}

		/** @brief Checks a submission's waits and signals, before the queue is given any of it. */
		static Result Dx12CheckSubmitPoints(Dx12Device* a_dev, const SubmitDesc& a_submit) noexcept {
			const auto check = [&](const TimelinePoint& a_point, const char* a_what) {
				auto* TL = a_dev->timelines.get(a_point.t);
				if (!TL || !TL->fence) {
					RHI_FAIL(Result::InvalidArgument);
				}
				if (a_point.value == 0 || a_point.value == UINT64_MAX) {
					spdlog::error("q_submit refused: {} timeline(index={}, gen={}, name='{}') with the invalid value {}", a_what, a_point.t.index, a_point.t.generation,
						TL->debugName, a_point.value);
					RHI_FAIL(Result::InvalidArgument);
				}
				if (const uint64_t completed = TL->fence->GetCompletedValue(); completed == UINT64_MAX) {
					Dx12LogTimelineHistory("q_submit saw UINT64_MAX", a_point.t, *TL, completed);
					LogDredData();
					return Result::InvalidArgument;
				}
				return Result::Ok;
			};
			for (uint32_t i = 0; i < a_submit.waits.size; ++i)
				if (const Result result = check(a_submit.waits.data[i], "a wait on"); result != Result::Ok)
					return result;
			for (uint32_t i = 0; i < a_submit.signals.size; ++i) {
				const TimelinePoint& signal = a_submit.signals.data[i];
				if (const Result result = check(signal, "a signal of"); result != Result::Ok)
					return result;
				uint64_t earlier = 0;
				for (uint32_t j = 0; j < i; ++j)
					if (const TimelinePoint& other = a_submit.signals.data[j]; other.t.index == signal.t.index && other.t.generation == signal.t.generation)
						earlier = (std::max)(earlier, other.value);
				if (!Dx12SignalRises("q_submit", signal, *a_dev->timelines.get(signal.t), earlier))
					return Result::InvalidArgument;
			}
			return Result::Ok;
		}

		static Result q_submit(Queue* q, Span<CommandList> lists, const SubmitDesc& s) noexcept {
			auto* qs = dx12_detail::QState(q);
			auto* dev = qs->dev;
			if (!dev) {
				RHI_FAIL(Result::InvalidArgument);
			}
			notes::NativeSubmit(q->GetKind());
			// Before the queue's lock: the signal may come from another thread's submission to this queue.
			Dx12WaitForSubmittedSignals(dev, s, lists);
			std::lock_guard progressLock(*qs->progressMutex);
			if (!qs->hasProgress) {
				Microsoft::WRL::ComPtr<ID3D12Fence> fence;
				if (SUCCEEDED(dev->pNativeDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) {
					fence->SetName(L"BasicRHI.QueueProgress");
					Dx12Timeline timeline(fence, dev);
					timeline.debugName = "BasicRHI.QueueProgress";
					qs->progress = dev->timelines.alloc(timeline);
					qs->hasProgress = true;
					qs->progressSeen->made.store(true, std::memory_order_release);
				}
			}
			for (auto& list : lists) {
				if (auto* listState = dx12_detail::CL(&list); !listState || listState->bundle) {
					spdlog::error("D3D12 queue submit rejected a {} command list", listState ? "secondary" : "null");
					RHI_FAIL(Result::InvalidArgument);
				}
				// ExecuteCommandLists on a list that is not closed removes the device: refuse the whole submission, by name.
				if (auto* listState = dx12_detail::CL(&list); listState->open || listState->closeFailed) {
					spdlog::error("D3D12 queue submit refused: command list '{}' {}; nothing of this submission runs", listState->debugName,
						listState->open ? "is still recording (End was not called)" : "failed to close (see its Close error above)");
					RHI_FAIL(Result::InvalidCall);
				}
			}
#if BASICRHI_ENABLE_TRACY_GPU_PROFILING
			for (auto& list : lists) {
				auto* listState = dx12_detail::CL(&list);
				if (!listState->tracyGpuZoneEvents.empty() &&
					listState->tracyGpuZoneEvents.front().context != qs->tracyGpuContext) {
					spdlog::error("D3D12 Tracy GPU zones must be submitted to the queue context used while recording.");
					return Result::InvalidArgument;
				}
			}
#endif

			if (const Result result = Dx12CheckSubmitPoints(dev, s); result != Result::Ok) {
				return result;
			}

			// Pre-waits
			for (auto& w : s.waits) {
				auto* TL = dev->timelines.get(w.t); if (!TL) {
					RHI_FAIL(Result::InvalidArgument);
				}
				Dx12RecordTimelineWait(*TL, *q, w.value, TL->fence->GetCompletedValue(), "q_submit");
				Dx12NoteTimelineQueueRef(dev, qs, *TL, w.value, true);
				if (FAILED(qs->pNativeQueue->Wait(TL->fence.Get(), w.value))) {
					RHI_FAIL(Result::InvalidArgument);
				}
			}

			if (Dx12ListLifetimeMode() > 0) {
				for (uint32_t i = 0; i < lists.size; ++i) {
					auto* listState = dx12_detail::CL(&lists.data[i]);
					uint64_t completed = 0;
					if (Dx12ListPending(*listState, completed))
						Dx12ListLifetimeViolation("submitted while its last submission is pending", *listState, completed, static_cast<int>(q->GetKind()));
					for (uint32_t j = 0; j < i; ++j)
						if (dx12_detail::CL(&lists.data[j]) == listState)
							Dx12ListLifetimeViolation("submitted twice in one submission", *listState, completed, static_cast<int>(q->GetKind()));
				}
			}

			if (Dx12KeptListCheckMode() > 0) {
				for (uint32_t i = 0; i < lists.size; ++i) {
					auto* list = dx12_detail::CL(&lists.data[i]);
					if (++list->submitsSinceReset == 2)
						Dx12KeptLearnThread(list->recordThread);
				}
			}

			// Queue::Progress counts this submission from here on. One that ends without its signal is taken back.
			struct UnderWay {
				Dx12QueueState& queue;
				explicit UnderWay(Dx12QueueState& state) noexcept : queue(state) {
					if (queue.hasProgress) queue.progressSeen->submitted.store(queue.progressSubmitted + 1, std::memory_order_release);
				}
				~UnderWay() { queue.progressSeen->submitted.store(queue.progressSubmitted, std::memory_order_release); }
			} underWay(*qs);

			// Execute command lists
			std::vector<ID3D12CommandList*> native; native.reserve(lists.size);
			for (auto& L : lists) {
				auto* w = dx12_detail::CL(&L);
				native.push_back(w->cl.Get());
			}
			if (!native.empty()) {
				const UINT64 infoQueueStart = Dx12GetInfoQueueMessageCount(dev->pNativeDevice.Get());
				for (auto& L : lists) {
					auto* commandList = dx12_detail::CL(&L);
					spdlog::debug(
						"DX12 ExecuteCommandLists queue={} list='{}'",
						static_cast<int>(q->GetKind()),
						commandList ? commandList->debugName : "<null>");
				}
				// Which lists begin a call of their own, decided before the first call so the crash markers know every list's place.
				thread_local std::vector<uint32_t> callStarts;
				callStarts.clear();
				if (dev->splitMovedLists && q->GetKind() != QueueKind::Copy) {
					uint64_t behind = 0;
					for (uint32_t i = 0; i < lists.size; ++i) {
						auto& list = *dx12_detail::CL(&lists.data[i]);
						if (Dx12StartsNewCall(list, behind) && i > 0) callStarts.push_back(i);
						behind = list.recording;
					}
				}
				Dx12StampCrashMarkerSubmit(*dev, lists, callStarts, static_cast<int>(q->GetKind()), qs->pNativeQueue.Get());
				Dx12TapSubmit(dev, lists, q->GetKind(), *qs);
				// A captured pass is submitted in pieces of its own.
				if (!Dx12SubmitPieces(dev, *qs, lists)) {
					uint32_t first = 0;
					for (const uint32_t start : callStarts) {
						qs->pNativeQueue->ExecuteCommandLists(start - first, native.data() + first);
						first = start;
					}
					qs->pNativeQueue->ExecuteCommandLists(static_cast<uint32_t>(native.size()) - first, native.data() + first);
				}
#if BASICRHI_ENABLE_TRACY_GPU_PROFILING
				for (auto& L : lists) {
					Dx12EmitSubmittedTracyGpuZones(*dx12_detail::CL(&L));
				}
#endif
				Dx12LogInfoQueueMessagesSince(dev->pNativeDevice.Get(), infoQueueStart, 64);
				spdlog::default_logger()->flush();
			}

			// The progress fence goes first: whoever sees one of the caller's signals then sees the queue's progress too.
			if (qs->hasProgress) {
				if (auto* progress = dev->timelines.get(qs->progress)) {
					const uint64_t value = qs->progressSubmitted + 1;
					if (SUCCEEDED(qs->pNativeQueue->Signal(progress->fence.Get(), value))) {
						qs->progressSubmitted = value;
						progress->RaiseSubmittedSignal(value);
						if (Dx12ListLifetimeMode() > 0) {
							for (auto& L : lists) {
								auto* listState = dx12_detail::CL(&L);
								listState->lastSubmitFence = progress->fence.Get();
								listState->lastSubmitValue = value;
								listState->lastSubmitQueueKind = static_cast<int>(q->GetKind());
								++listState->submitCount;
							}
						}
					}
				}
			}

			// Post-signals
			for (auto& sgn : s.signals) {
				auto* TL = dev->timelines.get(sgn.t); if (!TL) {
					RHI_FAIL(Result::InvalidArgument);
				}
				const uint64_t completedBefore = TL->fence->GetCompletedValue();
				if (completedBefore == UINT64_MAX) {
					Dx12LogTimelineHistory("q_submit post-signal saw UINT64_MAX before signal", sgn.t, *TL, completedBefore);
					LogDredData();
					return Result::InvalidArgument;
				}
				Dx12NoteTimelineQueueRef(dev, qs, *TL, sgn.value, false);
				if (const auto hr = qs->pNativeQueue->Signal(TL->fence.Get(), sgn.value); FAILED(hr)) {
					RHI_FAIL(ToRHI(hr));
				}
				Dx12RecordTimelineSignal(*TL, *q, sgn.value, completedBefore, lists.size, "q_submit");
			}
			if (qs->submitLog) {
				// Every list with the full log on; otherwise the first few, which the stall report names without an allocation here.
				std::vector<Dx12CommandList*> submitted;
				std::array<Dx12CommandList*, 8> first{};
				std::span<Dx12CommandList* const> named;
				if (Dx12SubmitLogEnabled()) {
					for (auto& L : lists) {
						auto* list = dx12_detail::CL(&L);
						for (auto& record : list->indirects)
							Dx12ReadIndirectWords(record);
						submitted.push_back(list);
					}
					named = submitted;
				} else {
					size_t count = 0;
					for (uint32_t i = 0; i < lists.size && count < first.size(); ++i)
						first[count++] = dx12_detail::CL(&lists.data[i]);
					named = { first.data(), count };
				}
				qs->submitLog->Note("submit", static_cast<uint32_t>(lists.size), std::span<const TimelinePoint>(s.waits.data, s.waits.size),
					std::span<const TimelinePoint>(s.signals.data, s.signals.size), named, qs->hasProgress ? qs->progressSubmitted : 0);
			}
			return Result::Ok;
		}

		static void q_checkDebugMessages(Queue* q) noexcept {
			auto* qs = dx12_detail::QState(q);
			if (!qs || !qs->dev) {
				return;
			}
			Dx12PollReShapeMessages(qs->dev);
			LogDredData();
		}

		static void Dx12CopyDebugString(char* dst, size_t dstSize, const char* src) noexcept {
			if (!dst || dstSize == 0) {
				return;
			}

			dst[0] = '\0';
			if (!src) {
				return;
			}

			const size_t srcLen = std::strlen(src);
			const size_t copyLen = (std::min)(srcLen, dstSize - 1);
			std::memcpy(dst, src, copyLen);
			dst[copyLen] = '\0';
		}

		static DebugInstrumentationPipelineKind Dx12MapReShapePipelineKind(uint32_t type) noexcept {
			return reshape::ReShapeMapPipelineKind(type);
		}

		static std::string Dx12MakePipelineUsageKey(uint64_t pipelineUid, std::string_view techniquePath) {
			return reshape::ReShapeMakePipelineUsageKey(pipelineUid, techniquePath);
		}

		static Dx12InstrumentationPipelineMetadata& Dx12GetOrCreatePipelineMetadataUnlocked(
			Dx12DebugInstrumentationSession& session,
			uint64_t pipelineUid) {
			return reshape::ReShapeGetOrCreatePipelineMetadataUnlocked(session, pipelineUid);
		}

		static void Dx12ObservePipelineUsageUnlocked(
			Dx12DebugInstrumentationSession& session,
			uint64_t pipelineUid,
			DebugInstrumentationPipelineKind kind,
			const char* label,
			const char* passName,
			const char* techniquePath) {
			reshape::ReShapeObservePipelineUsageUnlocked(session, pipelineUid, kind, label, passName, techniquePath);
		}

		static bool Dx12TryParseIssueUid(const char* message, const char* prefix, uint64_t& uid) noexcept {
			return reshape::ReShapeTryParseIssueUid(message, prefix, uid);
		}

		static std::string Dx12NormalizeShaderPath(std::string path) {
			std::transform(path.begin(), path.end(), path.begin(), [](unsigned char value) {
				return value == '\\'
					? '/'
					: static_cast<char>(std::tolower(value));
			});
			return path;
		}

		static std::string Dx12ExtractSourceLineText(std::string_view source, uint32_t zeroBasedLine) {
			if (source.empty()) {
				return {};
			}

			size_t lineStart = 0;
			for (uint32_t lineIndex = 0; lineIndex < zeroBasedLine; ++lineIndex) {
				const size_t newline = source.find('\n', lineStart);
				if (newline == std::string_view::npos) {
					return {};
				}
				lineStart = newline + 1;
			}

			size_t lineEnd = source.find('\n', lineStart);
			if (lineEnd == std::string_view::npos) {
				lineEnd = source.size();
			}
			if (lineEnd > lineStart && source[lineEnd - 1] == '\r') {
				--lineEnd;
			}

			return std::string(source.substr(lineStart, lineEnd - lineStart));
		}

		static std::string Dx12NormalizeSourceLineForMatching(std::string_view sourceLine) {
			const size_t first = sourceLine.find_first_not_of(" \t\r\n");
			if (first == std::string_view::npos) {
				return {};
			}

			const size_t last = sourceLine.find_last_not_of(" \t\r\n");
			return std::string(sourceLine.substr(first, last - first + 1u));
		}

		static bool Dx12DoesMappedSourceLineMatch(
			std::string_view sourceContents,
			uint32_t zeroBasedLine,
			std::string_view expectedSourceLine) {
			if (sourceContents.empty() || expectedSourceLine.empty()) {
				return false;
			}

			return Dx12NormalizeSourceLineForMatching(Dx12ExtractSourceLineText(sourceContents, zeroBasedLine))
				== Dx12NormalizeSourceLineForMatching(expectedSourceLine);
		}

		static std::string Dx12BuildSyntheticShaderSourcePath(uint64_t shaderUid, uint32_t fileUid) {
			char buffer[96] = {};
			std::snprintf(
				buffer,
				sizeof(buffer),
				"shader_%llu/file_%u.hlsl",
				static_cast<unsigned long long>(shaderUid),
				fileUid);
			return buffer;
		}

		static void Dx12AppendInstrumentationDiagnostic(
			Dx12Device* impl,
			DebugInstrumentationDiagnosticSeverity severity,
			const char* message,
			bool mirrorToSpdlog = true) noexcept;
		static void Dx12StoreInstrumentationDiagnosticUnlocked(
			Dx12DebugInstrumentationSession& session,
			DebugInstrumentationDiagnosticSeverity severity,
			const char* message);

		static constexpr uint32_t kDx12InvalidShaderSourceFileUid = 0xFFFFu;
		static constexpr uint32_t kDx12InvalidShaderSguid = (1u << 20u) - 1u;
		static constexpr uint32_t kDx12MaxShaderSourceMappingRequestAttempts = 4u;
		static constexpr size_t kDx12MaxRetainedInstrumentationDiagnostics = 2048;

		struct Dx12MappedShaderFileResolution {
			bool resolved = false;
			uint32_t resolvedFileUid = kDx12InvalidShaderSourceFileUid;
			bool resolvedLineMatched = false;
			bool requestedFileUidHadCandidate = false;
			bool requestedFileUidLineMatched = false;
			std::string requestedFilePath;
			std::string resolvedPath;
			std::string resolvedContents;
		};

		static void Dx12AppendShaderResolutionInfo(
			Dx12Device* impl,
			uint64_t sguid,
			uint64_t shaderGuid,
			uint32_t fileUid,
			uint32_t line,
			uint32_t requestAttempts,
			const char* reason) {
			if (!impl) {
				return;
			}

			char message[256] = {};
			std::snprintf(
				message,
				sizeof(message),
				"Shader resolution: SGUID %llu -> shader %llu, fileUID %u, line %u, attempt %u (%s)",
				static_cast<unsigned long long>(sguid),
				static_cast<unsigned long long>(shaderGuid),
				fileUid,
				line,
				requestAttempts,
				reason ? reason : "") ;
			Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Info, message, false);
		}

		static void Dx12AppendShaderCodeInfo(
			Dx12Device* impl,
			uint64_t shaderUid,
			bool found,
			bool native,
			uint32_t fileCount) {
			if (!impl) {
				return;
			}

			char message[256] = {};
			std::snprintf(
				message,
				sizeof(message),
				"Shader code response: shader %llu, found=%s, native=%s, fileCount=%u",
				static_cast<unsigned long long>(shaderUid),
				found ? "true" : "false",
				native ? "true" : "false",
				fileCount);
			Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Info, message, false);
		}

		static void Dx12AppendShaderEntryPointDiagnostic(
			Dx12Device* impl,
			uint64_t shaderUid,
			std::string_view entryPoint,
			bool found,
			bool native,
			uint32_t fileCount) {
			if (!impl || !found) {
				return;
			}

			if (!entryPoint.empty()) {
				char message[256] = {};
				std::snprintf(
					message,
					sizeof(message),
					"Shader code entry point: shader %llu -> %.*s",
					static_cast<unsigned long long>(shaderUid),
					static_cast<int>((std::min)(entryPoint.size(), static_cast<size_t>(160))),
					entryPoint.data());
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Info, message, false);
				return;
			}

			char message[256] = {};
			std::snprintf(
				message,
				sizeof(message),
				"Shader code response for shader %llu did not include an entry point name (native=%s, fileCount=%u).",
				static_cast<unsigned long long>(shaderUid),
				native ? "true" : "false",
				fileCount);
			Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Warning, message, false);
		}

		static bool Dx12HasShaderEntryPointLabel(std::string_view entryPoint) noexcept {
			return !entryPoint.empty();
		}

		static void Dx12AppendShaderCodeFileInfo(
			Dx12Device* impl,
			uint64_t shaderUid,
			uint32_t fileUid,
			std::string_view filename) {
			if (!impl) {
				return;
			}

			char message[320] = {};
			std::snprintf(
				message,
				sizeof(message),
				"Shader file response: shader %llu, fileUID %u, filename=%.*s",
				static_cast<unsigned long long>(shaderUid),
				fileUid,
				static_cast<int>((std::min)(filename.size(), static_cast<size_t>(180))),
				filename.data());
			Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Info, message, false);
		}

		static void Dx12AppendShaderCodeSyntheticFilenameInfo(
			Dx12Device* impl,
			uint64_t shaderUid,
			uint32_t fileUid,
			std::string_view syntheticPath,
			bool hasPooledSource) {
			if (!impl) {
				return;
			}

			char message[320] = {};
			std::snprintf(
				message,
				sizeof(message),
				"Shader file response for shader %llu, fileUID %u did not include a filename; using synthetic path %.*s (pooledSource=%s).",
				static_cast<unsigned long long>(shaderUid),
				fileUid,
				static_cast<int>((std::min)(syntheticPath.size(), static_cast<size_t>(160))),
				syntheticPath.data(),
				hasPooledSource ? "true" : "false");
			Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Warning, message, false);
		}

		static bool Dx12IsPrimaryShaderSourcePath(const std::string& path) {
			if (path.empty()) {
				return false;
			}

			const std::string normalized = Dx12NormalizeShaderPath(path);
			const auto extensionIndex = normalized.find_last_of('.');
			const std::string extension = extensionIndex == std::string::npos
				? std::string{}
				: normalized.substr(extensionIndex);
			if (normalized.ends_with(".dxil.txt")
				|| normalized.ends_with(".module.txt")
				|| normalized.find("gpu-reshape/") != std::string::npos
				|| normalized.find("/source/backends/dx12/") != std::string::npos
				|| normalized.find("/source/backends/vulkan/") != std::string::npos
				|| normalized.find("/modules/") != std::string::npos
				|| normalized.find("/generated/") != std::string::npos
				|| normalized.find("/unknown/") != std::string::npos) {
				return false;
			}

			return extension == ".hlsl"
				|| extension == ".hlsli"
				|| extension == ".fx"
				|| extension == ".fxh"
				|| extension == ".slang"
				|| extension == ".glsl"
				|| extension == ".comp"
				|| extension == ".vert"
				|| extension == ".frag";
		}

		static void Dx12PopulateShaderFileCandidate(
			const Dx12ShaderIssueMetadata& metadata,
			uint64_t shaderUid,
			uint32_t fileUid,
			std::string& sourcePath,
			std::string& sourceContents) {
			sourcePath.clear();
			sourceContents.clear();

			const auto pathIt = metadata.filePathsByUid.find(fileUid);
			if (pathIt != metadata.filePathsByUid.end() && !pathIt->second.empty()) {
				sourcePath = pathIt->second;
			}

			const auto contentsIt = metadata.fileContentsByUid.find(fileUid);
			if (contentsIt != metadata.fileContentsByUid.end() && !contentsIt->second.empty()) {
				sourceContents = contentsIt->second;
				if (sourcePath.empty()) {
					sourcePath = Dx12BuildSyntheticShaderSourcePath(shaderUid, fileUid);
				}
			}
		}

		static Dx12MappedShaderFileResolution Dx12AnalyzeMappedShaderFileResolution(
			const Dx12ShaderIssueMetadata& metadata,
			uint64_t shaderUid,
			const Dx12ShaderSourceMappingMetadata& mapping) {
			Dx12MappedShaderFileResolution result{};

			std::unordered_set<uint32_t> candidateFileUids;
			if (mapping.fileUid != kDx12InvalidShaderSourceFileUid) {
				candidateFileUids.insert(mapping.fileUid);
			}
			for (uint32_t fileUid : metadata.fileUids) {
				candidateFileUids.insert(fileUid);
			}
			for (const auto& [fileUid, path] : metadata.filePathsByUid) {
				(void)path;
				candidateFileUids.insert(fileUid);
			}
			for (const auto& [fileUid, contents] : metadata.fileContentsByUid) {
				(void)contents;
				candidateFileUids.insert(fileUid);
			}

			int bestRank = std::numeric_limits<int>::max();
			for (uint32_t candidateFileUid : candidateFileUids) {
				std::string candidatePath;
				std::string candidateContents;
				Dx12PopulateShaderFileCandidate(metadata, shaderUid, candidateFileUid, candidatePath, candidateContents);
				if (candidatePath.empty() && candidateContents.empty()) {
					continue;
				}

				const bool lineMatched = mapping.sourceLine.empty()
					? (candidateFileUid == mapping.fileUid)
					: Dx12DoesMappedSourceLineMatch(candidateContents, mapping.line, mapping.sourceLine);

				if (candidateFileUid == mapping.fileUid) {
					result.requestedFileUidHadCandidate = true;
					result.requestedFileUidLineMatched = lineMatched;
					result.requestedFilePath = candidatePath;
				}

				int rank = std::numeric_limits<int>::max();
				if (lineMatched) {
					if (candidateFileUid == mapping.fileUid) {
						rank = 0;
					} else if (!candidatePath.empty() && Dx12IsPrimaryShaderSourcePath(candidatePath)) {
						rank = 1;
					} else {
						rank = 2;
					}
				} else if (candidateFileUid == mapping.fileUid) {
					rank = 3;
				}

				if (rank < bestRank) {
					bestRank = rank;
					result.resolved = true;
					result.resolvedFileUid = candidateFileUid;
					result.resolvedLineMatched = lineMatched;
					result.resolvedPath = std::move(candidatePath);
					result.resolvedContents = std::move(candidateContents);
				}
			}

			return result;
		}

		static bool Dx12TryResolveMappedShaderFile(
			const Dx12ShaderIssueMetadata& metadata,
			uint64_t shaderUid,
			const Dx12ShaderSourceMappingMetadata& mapping,
			std::string& sourcePath,
			std::string& sourceContents) {
			Dx12MappedShaderFileResolution resolution = Dx12AnalyzeMappedShaderFileResolution(metadata, shaderUid, mapping);
			sourcePath = std::move(resolution.resolvedPath);
			sourceContents = std::move(resolution.resolvedContents);
			return resolution.resolved;
		}

		/** @brief Notes a source mapping that does not fit its file. The caller holds the session's mutex. */
		static void Dx12StoreShaderFileResolutionTelemetryUnlocked(
			Dx12DebugInstrumentationSession& session,
			uint64_t sguid,
			uint64_t shaderUid,
			const Dx12ShaderSourceMappingMetadata& mapping,
			const Dx12MappedShaderFileResolution& resolution) {
			if (sguid == 0 || !resolution.resolved) {
				return;
			}

			const bool suspicious = (mapping.fileUid != kDx12InvalidShaderSourceFileUid)
				&& (!resolution.requestedFileUidHadCandidate
					|| !resolution.requestedFileUidLineMatched
					|| resolution.resolvedFileUid != mapping.fileUid);
			if (!suspicious) {
				return;
			}

			if (!session.suspiciousShaderFileResolutionTelemetrySguids.insert(sguid).second) {
				return;
			}

			const std::string normalizedSourceLine = Dx12NormalizeSourceLineForMatching(mapping.sourceLine);
			char message[768] = {};
			std::snprintf(
				message,
				sizeof(message),
				"Shader file resolution telemetry: SGUID %llu shader %llu mapped fileUID %u line %u resolved to fileUID %u; requestedCandidate=%s requestedLineMatch=%s resolvedLineMatch=%s mappedPath=%.*s resolvedPath=%.*s sourceLine=%.*s",
				static_cast<unsigned long long>(sguid),
				static_cast<unsigned long long>(shaderUid),
				mapping.fileUid,
				mapping.line,
				resolution.resolvedFileUid,
				resolution.requestedFileUidHadCandidate ? "true" : "false",
				resolution.requestedFileUidLineMatched ? "true" : "false",
				resolution.resolvedLineMatched ? "true" : "false",
				static_cast<int>((std::min)(resolution.requestedFilePath.size(), static_cast<size_t>(120))),
				resolution.requestedFilePath.data(),
				static_cast<int>((std::min)(resolution.resolvedPath.size(), static_cast<size_t>(120))),
				resolution.resolvedPath.data(),
				static_cast<int>((std::min)(normalizedSourceLine.size(), static_cast<size_t>(120))),
				normalizedSourceLine.data());
			Dx12StoreInstrumentationDiagnosticUnlocked(session, DebugInstrumentationDiagnosticSeverity::Warning, message);
		}

		static std::string Dx12NormalizeIssueMessageForDeduplication(std::string_view input) {
			return reshape::ReShapeNormalizeIssueMessageForDeduplication(input);
		}

		static void Dx12AppendRollingExecutionUid(std::vector<uint32_t>& rollingExecutionUids, uint32_t rollingExecutionUid) {
			reshape::ReShapeAppendRollingExecutionUid(rollingExecutionUids, rollingExecutionUid);
		}

		static std::string Dx12BuildExecutionDetailRetentionKey(const Dx12InstrumentationExecutionDetail& detail) {
			return reshape::ReShapeBuildExecutionDetailRetentionKey(detail);
		}

		template <typename TTraceback>
		static Dx12InstrumentationTracebackDetail Dx12BuildTracebackDetail(const TTraceback* traceback) {
			Dx12InstrumentationTracebackDetail detail{};
			if (!traceback) {
				return detail;
			}

			detail.valid = true;
			detail.executionFlag = traceback->executionFlag;
			detail.rollingExecutionUid = traceback->rollingExecutionUID;
			detail.pipelineUid = traceback->pipelineUid;
			std::copy(std::begin(traceback->markerHashes32), std::end(traceback->markerHashes32), detail.markerHashes32.begin());
			detail.queueUid = traceback->queueUid;
			detail.kernelLaunch = { traceback->kernelLaunchX, traceback->kernelLaunchY, traceback->kernelLaunchZ };
			detail.thread = { traceback->threadX, traceback->threadY, traceback->threadZ };
			return detail;
		}

		static void Dx12AppendExecutionDetailUnlocked(Dx12DebugInstrumentationSession& session, Dx12InstrumentationExecutionDetail detail) {
			reshape::ReShapeAppendExecutionDetailUnlocked(session, std::move(detail));
		}

		static bool Dx12RetainExecutionDetailUnlocked(Dx12DebugInstrumentationSession& session, uint64_t detailId) {
			return reshape::ReShapeRetainExecutionDetailUnlocked(session, detailId);
		}

		static bool Dx12TryFindFallbackShaderFileUid(
			const Dx12ShaderIssueMetadata& metadata,
			uint32_t& fileUid) {
			auto classifyUid = [&](uint32_t uid) {
				const auto pathIt = metadata.filePathsByUid.find(uid);
				const auto contentsIt = metadata.fileContentsByUid.find(uid);
				const bool hasPath = pathIt != metadata.filePathsByUid.end() && !pathIt->second.empty();
				const bool hasContents = contentsIt != metadata.fileContentsByUid.end() && !contentsIt->second.empty();
				const bool isPrimary = hasPath && Dx12IsPrimaryShaderSourcePath(pathIt->second);
				if (isPrimary && hasContents) {
					return 0;
				}
				if (hasPath && hasContents) {
					return 1;
				}
				if (isPrimary && hasPath) {
					return 2;
				}
				if (hasPath) {
					return 3;
				}
				if (hasContents) {
					return 4;
				}
				return 5;
			};

			bool found = false;
			int bestClass = 6;
			auto considerUid = [&](uint32_t uid) {
				const int candidateClass = classifyUid(uid);
				if (candidateClass >= bestClass) {
					return;
				}
				bestClass = candidateClass;
				fileUid = uid;
				found = candidateClass < 5;
			};

			for (uint32_t uid : metadata.fileUids) {
				considerUid(uid);
				if (bestClass == 0) {
					return true;
				}
			}

			for (const auto& [uid, path] : metadata.filePathsByUid) {
				(void)path;
				considerUid(uid);
				if (bestClass == 0) {
					return true;
				}
			}

			for (const auto& [uid, contents] : metadata.fileContentsByUid) {
				(void)contents;
				considerUid(uid);
				if (bestClass == 0) {
					return true;
				}
			}

			return found;
		}

		static void Dx12AssignFallbackShaderFile(
			const Dx12ShaderIssueMetadata& metadata,
			uint64_t shaderUid,
			std::string& sourcePath,
			std::string& sourceContents) {
			uint32_t fallbackFileUid = kDx12InvalidShaderSourceFileUid;
			if (!Dx12TryFindFallbackShaderFileUid(metadata, fallbackFileUid)) {
				return;
			}

			if (sourcePath.empty()) {
				const auto pathIt = metadata.filePathsByUid.find(fallbackFileUid);
				if (pathIt != metadata.filePathsByUid.end() && !pathIt->second.empty()) {
					sourcePath = pathIt->second;
				}
			}

			if (sourceContents.empty()) {
				const auto contentsIt = metadata.fileContentsByUid.find(fallbackFileUid);
				if (contentsIt != metadata.fileContentsByUid.end() && !contentsIt->second.empty()) {
					sourceContents = contentsIt->second;
				}
			}

			if (sourcePath.empty() && !sourceContents.empty()) {
				sourcePath = Dx12BuildSyntheticShaderSourcePath(shaderUid, fallbackFileUid);
			}
		}

		static uint64_t Dx12ResolveExecutionDetailShaderUidUnlocked(
			const Dx12DebugInstrumentationSession& session,
			const Dx12InstrumentationExecutionDetail& detail) noexcept {
			if (detail.shaderUid != 0) {
				return detail.shaderUid;
			}

			if (detail.sguid == 0) {
				return 0;
			}

			const auto mappingIt = session.shaderSourceMappings.find(detail.sguid);
			if (mappingIt != session.shaderSourceMappings.end() && mappingIt->second.resolved) {
				return mappingIt->second.shaderGuid;
			}

			return 0;
		}

		static std::string Dx12ResolveExecutionDetailPipelineLabelUnlocked(
			const Dx12DebugInstrumentationSession& session,
			uint64_t pipelineUid) {
			return reshape::ReShapeFormatPipelineLabel(pipelineUid, session.pipelineNames);
		}

		static bool Dx12ExecutionDetailHasPathUnlocked(
			const Dx12DebugInstrumentationSession& session,
			const Dx12InstrumentationExecutionDetail& detail,
			std::string_view expectedPath) {
			if (expectedPath.empty()) {
				return true;
			}

			const std::string expected(expectedPath);
			const uint64_t resolvedShaderUid = Dx12ResolveExecutionDetailShaderUidUnlocked(session, detail);
			const auto metadataIt = resolvedShaderUid != 0
				? session.shaderMetadata.find(resolvedShaderUid)
				: session.shaderMetadata.end();

			if (detail.sguid != 0) {
				const auto mappingIt = session.shaderSourceMappings.find(detail.sguid);
				if (mappingIt != session.shaderSourceMappings.end() && mappingIt->second.resolved && metadataIt != session.shaderMetadata.end()) {
					std::string resolvedPath;
					std::string resolvedContents;
					if (Dx12TryResolveMappedShaderFile(metadataIt->second, resolvedShaderUid, mappingIt->second, resolvedPath, resolvedContents)
						&& resolvedPath == expected) {
						return true;
					}
				}
			}

			if (metadataIt == session.shaderMetadata.end()) {
				return false;
			}

			return std::find(
				metadataIt->second.filePaths.begin(),
				metadataIt->second.filePaths.end(),
				expected) != metadataIt->second.filePaths.end();
		}

		static bool Dx12IssueMatchesExecutionDetailUnlocked(
			const Dx12DebugInstrumentationSession& session,
			const DebugInstrumentationIssue& issue,
			const Dx12InstrumentationExecutionDetail& detail) {
			if (issue.severity != detail.severity) {
				return false;
			}

			if (Dx12NormalizeIssueMessageForDeduplication(issue.message) != Dx12NormalizeIssueMessageForDeduplication(detail.message)) {
				return false;
			}

			if (issue.type == DebugInstrumentationIssueType::Pipeline) {
				return detail.pipelineUid != 0 && issue.objectUid == detail.pipelineUid;
			}

			if (issue.type != DebugInstrumentationIssueType::ShaderFile) {
				return false;
			}

			const uint64_t resolvedShaderUid = Dx12ResolveExecutionDetailShaderUidUnlocked(session, detail);
			const uint64_t expectedObjectUid = resolvedShaderUid != 0 ? resolvedShaderUid : detail.sguid;
			if (expectedObjectUid == 0 || issue.objectUid != expectedObjectUid) {
				return false;
			}

			if (issue.parentPipelineUid != 0 && detail.pipelineUid != 0 && issue.parentPipelineUid != detail.pipelineUid) {
				return false;
			}

			if (issue.path[0] != '\0' && !Dx12ExecutionDetailHasPathUnlocked(session, detail, issue.path)) {
				return false;
			}

			return true;
		}

		static debug::InstrumentationExecutionDetailKind Dx12MapExecutionDetailKind(Dx12InstrumentationExecutionKind kind) noexcept {
			switch (kind) {
			case Dx12InstrumentationExecutionKind::DescriptorMismatch:
				return debug::InstrumentationExecutionDetailKind::DescriptorMismatch;
			case Dx12InstrumentationExecutionKind::ResourceIndexOutOfBounds:
				return debug::InstrumentationExecutionDetailKind::ResourceIndexOutOfBounds;
			default:
				return debug::InstrumentationExecutionDetailKind::Unknown;
			}
		}

		static debug::InstrumentationExecutionDetailSnapshot Dx12BuildExecutionDetailSnapshotUnlocked(
			const Dx12DebugInstrumentationSession& session,
			const Dx12InstrumentationExecutionDetail& detail) {
			debug::InstrumentationExecutionDetailSnapshot snapshot{};
			snapshot.detailId = detail.detailId;
			snapshot.pipelineUid = detail.pipelineUid;
			snapshot.shaderUid = Dx12ResolveExecutionDetailShaderUidUnlocked(session, detail);
			snapshot.sguid = detail.sguid;
			snapshot.severity = detail.severity;
			snapshot.kind = Dx12MapExecutionDetailKind(detail.kind);
			snapshot.pipelineLabel = Dx12ResolveExecutionDetailPipelineLabelUnlocked(session, detail.pipelineUid);
			snapshot.message = detail.message;

			snapshot.traceback.valid = detail.traceback.valid;
			snapshot.traceback.executionFlag = detail.traceback.executionFlag;
			snapshot.traceback.rollingExecutionUid = detail.traceback.rollingExecutionUid;
			snapshot.traceback.queueUid = detail.traceback.queueUid;
			snapshot.traceback.markerHashes32 = detail.traceback.markerHashes32;
			snapshot.traceback.kernelLaunch = detail.traceback.kernelLaunch;
			snapshot.traceback.thread = detail.traceback.thread;
			if (detail.traceback.valid) {
				const auto stackIt = session.executionStacks.find(detail.traceback.rollingExecutionUid);
				if (stackIt != session.executionStacks.end()) {
					snapshot.traceback.hostStackTrace = stackIt->second;
				}
			}

			snapshot.descriptorMismatch.hasDetail = detail.descriptorMismatch.hasDetail;
			snapshot.descriptorMismatch.token = detail.descriptorMismatch.token;
			snapshot.descriptorMismatch.compileType = detail.descriptorMismatch.compileType;
			snapshot.descriptorMismatch.runtimeType = detail.descriptorMismatch.runtimeType;
			snapshot.descriptorMismatch.isUndefined = detail.descriptorMismatch.isUndefined;
			snapshot.descriptorMismatch.isOutOfBounds = detail.descriptorMismatch.isOutOfBounds;
			snapshot.descriptorMismatch.isTableNotBound = detail.descriptorMismatch.isTableNotBound;

			snapshot.resourceBounds.hasDetail = detail.resourceBounds.hasDetail;
			snapshot.resourceBounds.token = detail.resourceBounds.token;
			snapshot.resourceBounds.coordinate = detail.resourceBounds.coordinate;
			snapshot.resourceBounds.isTexture = detail.resourceBounds.isTexture;
			snapshot.resourceBounds.isWrite = detail.resourceBounds.isWrite;

			if (detail.sguid != 0) {
				const auto mappingIt = session.shaderSourceMappings.find(detail.sguid);
				if (mappingIt != session.shaderSourceMappings.end() && mappingIt->second.resolved) {
					snapshot.sourceLine = mappingIt->second.line;
					snapshot.sourceColumn = mappingIt->second.column;
					snapshot.sourceText = mappingIt->second.sourceLine;

					const uint64_t shaderUid = snapshot.shaderUid;
					const auto metadataIt = shaderUid != 0
						? session.shaderMetadata.find(shaderUid)
						: session.shaderMetadata.end();
					if (metadataIt != session.shaderMetadata.end()) {
						snapshot.entryPoint = metadataIt->second.entryPoint;
						Dx12TryResolveMappedShaderFile(
							metadataIt->second,
							shaderUid,
							mappingIt->second,
							snapshot.sourcePath,
							snapshot.sourceContents);

						Dx12AssignFallbackShaderFile(
							metadataIt->second,
							shaderUid,
							snapshot.sourcePath,
							snapshot.sourceContents);

						if (snapshot.sourceText.empty() && !snapshot.sourceContents.empty()) {
							snapshot.sourceText = Dx12ExtractSourceLineText(snapshot.sourceContents, snapshot.sourceLine);
						}
					}
				}
			}

			if (snapshot.sourcePath.empty() && detail.sguid != 0) {
				char buffer[64] = {};
				std::snprintf(buffer, sizeof(buffer), "SGUID %llu", static_cast<unsigned long long>(detail.sguid));
				snapshot.sourcePath = buffer;
			}

			return snapshot;
		}

		static std::vector<debug::InstrumentationExecutionDetailSnapshot> Dx12CollectExecutionDetailSnapshotsUnlocked(
			const Dx12DebugInstrumentationSession& session,
			const DebugInstrumentationIssue& issue) {
			return reshape::ReShapeCollectExecutionDetailSnapshotsUnlocked(
				session,
				issue,
				[&](const Dx12InstrumentationExecutionDetail& detail) {
					return Dx12IssueMatchesExecutionDetailUnlocked(session, issue, detail);
				},
				[&](const Dx12InstrumentationExecutionDetail& detail) {
					return Dx12BuildExecutionDetailSnapshotUnlocked(session, detail);
				});
		}

		static bool Dx12HasPendingPipelineIssueUnlocked(const Dx12DebugInstrumentationSession& session,
			DebugInstrumentationDiagnosticSeverity severity,
			uint64_t pipelineUid,
			const char* message) {
			return reshape::ReShapeHasPendingPipelineIssueUnlocked(session, severity, pipelineUid, message);
		}

		static bool Dx12HasPendingShaderIssueUnlocked(const Dx12DebugInstrumentationSession& session,
			DebugInstrumentationDiagnosticSeverity severity,
			uint64_t shaderUid,
			uint64_t pipelineUid,
			uint64_t sguid,
			const char* message) {
			return reshape::ReShapeHasPendingShaderIssueUnlocked(session, severity, shaderUid, pipelineUid, sguid, message);
		}

		static void Dx12QueuePendingPipelineIssueUnlocked(Dx12DebugInstrumentationSession& session,
			DebugInstrumentationDiagnosticSeverity severity,
			uint64_t pipelineUid,
			const char* message,
			uint32_t rollingExecutionUid = 0) {
			reshape::ReShapeQueuePendingPipelineIssueUnlocked(session, severity, pipelineUid, message, rollingExecutionUid);
		}

		static void Dx12QueuePendingShaderIssueUnlocked(Dx12DebugInstrumentationSession& session,
			DebugInstrumentationDiagnosticSeverity severity,
			uint64_t shaderUid,
			uint64_t pipelineUid,
			uint64_t sguid,
			const char* message,
			uint32_t rollingExecutionUid = 0) {
			reshape::ReShapeQueuePendingShaderIssueUnlocked(session, severity, shaderUid, pipelineUid, sguid, message, rollingExecutionUid);

			if (shaderUid) {
				Dx12ShaderIssueMetadata& metadata = session.shaderMetadata[shaderUid];
				if (!metadata.requested) {
					session.pendingShaderCodeRequests.insert(shaderUid);
				}
			}
		}

		static void Dx12MarkIssueFromMessageUnlocked(Dx12DebugInstrumentationSession& session,
			DebugInstrumentationDiagnosticSeverity severity,
			const char* message) {
			reshape::ReShapeMarkIssueFromMessage(
				severity,
				message,
				[&](uint64_t pipelineUid, const char* issueMessage) {
					Dx12QueuePendingPipelineIssueUnlocked(session, severity, pipelineUid, issueMessage);
				},
				[&](uint64_t shaderUid, const char* issueMessage) {
					Dx12QueuePendingShaderIssueUnlocked(session, severity, shaderUid, 0, 0, issueMessage);
				});
		}

		static void Dx12RebuildInstrumentationIssuesUnlocked(Dx12DebugInstrumentationSession& session) {
			if (!session.issuesDirty) {
				return;
			}

			session.issues.clear();
			std::unordered_set<std::string> keys;

			auto tryAppendIssue = [&](const DebugInstrumentationIssue& issue) {
				reshape::ReShapeAppendUniqueIssue(session.issues, keys, issue);
			};

			for (const Dx12PendingInstrumentationPipelineIssue& pendingIssue : session.pendingPipelineIssues) {
				DebugInstrumentationIssue issue{};
				issue.severity = pendingIssue.severity;
				issue.type = DebugInstrumentationIssueType::Pipeline;
				issue.objectUid = pendingIssue.pipelineUid;
				const auto pipelineNameIt = session.pipelineNames.find(pendingIssue.pipelineUid);
				if (pipelineNameIt != session.pipelineNames.end() && !pipelineNameIt->second.empty()) {
					char label[128] = {};
					std::snprintf(
						label,
						sizeof(label),
						"%s (UID %llu)",
						pipelineNameIt->second.c_str(),
						static_cast<unsigned long long>(pendingIssue.pipelineUid));
					Dx12CopyDebugString(issue.label, sizeof(issue.label), label);
				} else {
					char label[64] = {};
					std::snprintf(label, sizeof(label), "Pipeline %llu", static_cast<unsigned long long>(pendingIssue.pipelineUid));
					Dx12CopyDebugString(issue.label, sizeof(issue.label), label);
				}
				Dx12CopyDebugString(issue.message, sizeof(issue.message), pendingIssue.message.c_str());
				tryAppendIssue(issue);
			}

			for (const Dx12PendingInstrumentationShaderIssue& pendingIssue : session.pendingShaderIssues) {
				uint64_t resolvedShaderUid = pendingIssue.shaderUid;
				if (!resolvedShaderUid && pendingIssue.sguid != 0) {
					const auto mappingIt = session.shaderSourceMappings.find(pendingIssue.sguid);
					if (mappingIt != session.shaderSourceMappings.end() && mappingIt->second.resolved && mappingIt->second.shaderGuid != 0) {
						resolvedShaderUid = mappingIt->second.shaderGuid;
						Dx12ShaderIssueMetadata& metadata = session.shaderMetadata[resolvedShaderUid];
						if (!metadata.requested) {
							session.pendingShaderCodeRequests.insert(resolvedShaderUid);
						}
					}
				}

				const auto metadataIt = resolvedShaderUid != 0
					? session.shaderMetadata.find(resolvedShaderUid)
					: session.shaderMetadata.end();
				std::string resolvedFilePath;
				std::string shaderEntryPoint;
				bool hasInternalFilePaths = false;
				bool nativeNoSourceShader = false;
				const Dx12ShaderSourceMappingMetadata* resolvedMapping = nullptr;
				if (pendingIssue.sguid != 0) {
					const auto mappingIt = session.shaderSourceMappings.find(pendingIssue.sguid);
					if (mappingIt != session.shaderSourceMappings.end() && mappingIt->second.resolved) {
						resolvedMapping = &mappingIt->second;
					}
				}
				if (metadataIt != session.shaderMetadata.end()) {
					nativeNoSourceShader = metadataIt->second.nativeBinary && !metadataIt->second.hasDebugFiles;
					shaderEntryPoint = metadataIt->second.entryPoint;
					if (resolvedMapping) {
						Dx12MappedShaderFileResolution resolution = Dx12AnalyzeMappedShaderFileResolution(
							metadataIt->second,
							resolvedShaderUid,
							*resolvedMapping);
						resolvedFilePath = resolution.resolvedPath;
						Dx12StoreShaderFileResolutionTelemetryUnlocked(
							session,
							pendingIssue.sguid,
							resolvedShaderUid,
							*resolvedMapping,
							resolution);
					}
					std::string fallbackContents;
					Dx12AssignFallbackShaderFile(
						metadataIt->second,
						resolvedShaderUid,
						resolvedFilePath,
						fallbackContents);
					for (const std::string& filePath : metadataIt->second.filePaths) {
						if (Dx12IsPrimaryShaderSourcePath(filePath)) {
							if (resolvedFilePath.empty()) {
								resolvedFilePath = filePath;
							}
						} else {
							hasInternalFilePaths = true;
						}
					}
				}
				const bool hasSourceMapping = pendingIssue.sguid != 0
					&& session.shaderSourceMappings.contains(pendingIssue.sguid)
					&& session.shaderSourceMappings.find(pendingIssue.sguid)->second.resolved;

				if (resolvedFilePath.empty()) {
					if (nativeNoSourceShader && !hasSourceMapping && pendingIssue.sguid == 0) {
						continue;
					}

					if (hasInternalFilePaths && !hasSourceMapping && pendingIssue.sguid == 0) {
						continue;
					}

					DebugInstrumentationIssue issue{};
					issue.severity = pendingIssue.severity;
					issue.type = DebugInstrumentationIssueType::ShaderFile;
					issue.objectUid = resolvedShaderUid != 0 ? resolvedShaderUid : pendingIssue.sguid;
					issue.parentPipelineUid = pendingIssue.pipelineUid;
					if (Dx12HasShaderEntryPointLabel(shaderEntryPoint)) {
						Dx12CopyDebugString(issue.label, sizeof(issue.label), shaderEntryPoint.c_str());
					} else {
						char label[64] = {};
						if (resolvedShaderUid != 0) {
							std::snprintf(label, sizeof(label), "Shader %llu", static_cast<unsigned long long>(resolvedShaderUid));
						} else {
							std::snprintf(label, sizeof(label), "Shader SGUID %llu", static_cast<unsigned long long>(pendingIssue.sguid));
						}
						Dx12CopyDebugString(issue.label, sizeof(issue.label), label);
					}
					Dx12CopyDebugString(issue.message, sizeof(issue.message), pendingIssue.message.c_str());
					tryAppendIssue(issue);
					continue;
				}

				DebugInstrumentationIssue issue{};
				issue.severity = pendingIssue.severity;
				issue.type = DebugInstrumentationIssueType::ShaderFile;
				issue.objectUid = resolvedShaderUid != 0 ? resolvedShaderUid : pendingIssue.sguid;
				issue.parentPipelineUid = pendingIssue.pipelineUid;
				if (Dx12HasShaderEntryPointLabel(shaderEntryPoint)) {
					Dx12CopyDebugString(issue.label, sizeof(issue.label), shaderEntryPoint.c_str());
				}
				Dx12CopyDebugString(issue.path, sizeof(issue.path), resolvedFilePath.c_str());
				Dx12CopyDebugString(issue.message, sizeof(issue.message), pendingIssue.message.c_str());
				tryAppendIssue(issue);
			}

			session.issuesDirty = false;
		}

		/** @brief Keeps a diagnostic, once per message. The caller holds the session's mutex. */
		static void Dx12StoreInstrumentationDiagnosticUnlocked(
			Dx12DebugInstrumentationSession& session,
			DebugInstrumentationDiagnosticSeverity severity,
			const char* message) {
			auto& diagnostics = session.diagnostics;
			const std::string normalizedMessage = Dx12NormalizeIssueMessageForDeduplication(message);
			for (const DebugInstrumentationDiagnostic& existing : diagnostics) {
				if (existing.severity == severity && Dx12NormalizeIssueMessageForDeduplication(existing.message) == normalizedMessage) {
					return;
				}
			}

			if (diagnostics.size() >= kDx12MaxRetainedInstrumentationDiagnostics) {
				diagnostics.pop_front();
			}

			DebugInstrumentationDiagnostic diagnostic{};
			diagnostic.severity = severity;
			Dx12CopyDebugString(diagnostic.message, sizeof(diagnostic.message), message);
			diagnostics.push_back(diagnostic);
		}

		static void Dx12AppendInstrumentationDiagnostic(
			Dx12Device* impl,
			DebugInstrumentationDiagnosticSeverity severity,
			const char* message,
			bool mirrorToSpdlog) noexcept {
			if (!impl) {
				return;
			}

			const char* safeMessage = message ? message : "";
			if (mirrorToSpdlog) {
				switch (severity) {
				case DebugInstrumentationDiagnosticSeverity::Info:
					spdlog::info("GPU-Reshape: {}", safeMessage);
					break;
				case DebugInstrumentationDiagnosticSeverity::Warning:
					spdlog::warn("GPU-Reshape: {}", safeMessage);
					break;
				case DebugInstrumentationDiagnosticSeverity::Error:
				default:
					spdlog::error("GPU-Reshape: {}", safeMessage);
					break;
			}
			}

			std::lock_guard guard(impl->debugInstrumentation.mutex);
			Dx12StoreInstrumentationDiagnosticUnlocked(impl->debugInstrumentation, severity, safeMessage);
			Dx12MarkIssueFromMessageUnlocked(impl->debugInstrumentation, severity, safeMessage);
		}

		#if BASICRHI_ENABLE_RESHAPE
		static Dx12ReShapeRuntime* Dx12GetReShapeRuntime(Dx12Device* impl) noexcept {
			return impl ? static_cast<Dx12ReShapeRuntime*>(impl->debugInstrumentation.runtime) : nullptr;
		}

		static Result Dx12CommitReShapeMessages(Dx12Device* impl, MessageStream& stream) noexcept;
		static Result Dx12RefreshReShapeFeatures(Dx12Device* impl) noexcept;

		static uint64_t Dx12FindFeatureBitByNameUnlocked(const Dx12DebugInstrumentationSession& session, const char* featureName) noexcept {
			return reshape::ReShapeFindFeatureBitByNameUnlocked(session, featureName);
		}

		static void Dx12BuildDefaultInstrumentationSpecialization(MessageStream& out) noexcept {
			reshape::ReShapeBuildDefaultInstrumentationSpecialization(out);
		}

		template <typename TMessage>
		static uint32_t Dx12GetChunkMask(const TMessage& message) noexcept {
			return reshape::ReShapeGetChunkMask(message);
		}

		static void Dx12QueueShaderSourceMappingRequestUnlocked(Dx12DebugInstrumentationSession& session, uint64_t sguid) noexcept {
			if (!sguid || sguid == kDx12InvalidShaderSguid) {
				return;
			}

			auto& mapping = session.shaderSourceMappings[sguid];
			if (mapping.requestAttempts >= kDx12MaxShaderSourceMappingRequestAttempts
				|| mapping.requested
				|| session.requestedShaderSourceMappings.count(sguid)
				|| session.pendingShaderSourceMappingRequests.count(sguid)) {
				return;
			}

			session.pendingShaderSourceMappingRequests.insert(sguid);
		}

		static std::string Dx12FormatShaderSourceMappingSuffix(const Dx12DebugInstrumentationSession& session, uint64_t sguid) {
			if (!sguid) {
				return {};
			}

			auto it = session.shaderSourceMappings.find(sguid);
			if (it == session.shaderSourceMappings.end() || !it->second.resolved) {
				char buffer[64] = {};
				std::snprintf(buffer, sizeof(buffer), " [SGUID %llu]", static_cast<unsigned long long>(sguid));
				return std::string(buffer);
			}

			const Dx12ShaderSourceMappingMetadata& mapping = it->second;
			std::string suffix;
			if (mapping.fileUid != kDx12InvalidShaderSourceFileUid) {
				char location[96] = {};
				std::snprintf(
					location,
					sizeof(location),
					" [line %u, col %u]",
					mapping.line + 1,
					mapping.column + 1);
				suffix = location;
			}
			if (!mapping.sourceLine.empty()) {
				if (!suffix.empty()) {
					suffix += " ";
				}
				suffix += mapping.sourceLine;
			}
			return suffix;
		}

		static std::string Dx12FormatTracebackSuffix(const Dx12DebugInstrumentationSession& session, uint32_t rollingExecutionUid, uint32_t pipelineUid) {
			if (!rollingExecutionUid && !pipelineUid) {
				return {};
			}

			char header[96] = {};
			std::snprintf(
				header,
				sizeof(header),
				" [pipeline %u, execution %u]",
				pipelineUid,
				rollingExecutionUid);

			std::string suffix(header);
			auto stackIt = session.executionStacks.find(rollingExecutionUid);
			if (stackIt != session.executionStacks.end() && !stackIt->second.empty()) {
				suffix += "\nHost Stack Trace:\n";
				suffix += stackIt->second;
			}
			return suffix;
		}

		static std::string Dx12FormatDescriptorMismatchMessage(
			const Dx12DebugInstrumentationSession& session,
			const DescriptorMismatchMessage& message,
			const DescriptorMismatchMessage::TracebackChunk* traceback) {
			static constexpr const char* kTypeNames[] = { "Texture", "Buffer", "CBuffer", "Sampler" };

			std::string text;
			if (message.isUndefined) {
				text = "Descriptor is undefined";
			} else if (message.isOutOfBounds) {
				text = "Descriptor indexing out of bounds";
			} else if (message.isTableNotBound) {
				text = "Descriptor table not bound";
			} else {
				text = "Descriptor mismatch detected";
			}

			text += ", shader expected ";
			text += kTypeNames[message.compileType & 0x3u];
			if (!message.isUndefined && !message.isOutOfBounds && !message.isTableNotBound) {
				text += " but received ";
				text += kTypeNames[message.runtimeType & 0x3u];
			}

			text += Dx12FormatShaderSourceMappingSuffix(session, message.sguid);
			if (traceback) {
				text += Dx12FormatTracebackSuffix(session, traceback->rollingExecutionUID, traceback->pipelineUid);
			}

			return text;
		}

		static std::string Dx12FormatResourceBoundsMessage(
			const Dx12DebugInstrumentationSession& session,
			const ResourceIndexOutOfBoundsMessage& message,
			const ResourceIndexOutOfBoundsMessage::TracebackChunk* traceback) {
			std::string text = message.isTexture ? "Texture" : "Buffer";
			text += message.isWrite ? " write out of bounds" : " read out of bounds";
			text += Dx12FormatShaderSourceMappingSuffix(session, message.sguid);
			if (traceback) {
				text += Dx12FormatTracebackSuffix(session, traceback->rollingExecutionUID, traceback->pipelineUid);
			}
			return text;
		}

		static void Dx12AppendDescriptorMismatchExecutionDetailUnlocked(
			Dx12DebugInstrumentationSession& session,
			uint64_t shaderUid,
			const DescriptorMismatchMessage& message,
			const DescriptorMismatchMessage::DetailChunk* detailChunk,
			const DescriptorMismatchMessage::TracebackChunk* traceback,
			const char* formattedMessage) {
			Dx12InstrumentationExecutionDetail detail{};
			detail.severity = DebugInstrumentationDiagnosticSeverity::Error;
			detail.kind = Dx12InstrumentationExecutionKind::DescriptorMismatch;
			detail.shaderUid = shaderUid;
			detail.pipelineUid = traceback ? traceback->pipelineUid : 0;
			detail.sguid = message.sguid;
			detail.message = formattedMessage ? formattedMessage : "";
			detail.traceback = Dx12BuildTracebackDetail(traceback);
			detail.descriptorMismatch.hasDetail = detailChunk != nullptr;
			detail.descriptorMismatch.token = detailChunk ? detailChunk->token : 0;
			detail.descriptorMismatch.compileType = message.compileType;
			detail.descriptorMismatch.runtimeType = message.runtimeType;
			detail.descriptorMismatch.isUndefined = message.isUndefined != 0;
			detail.descriptorMismatch.isOutOfBounds = message.isOutOfBounds != 0;
			detail.descriptorMismatch.isTableNotBound = message.isTableNotBound != 0;
			Dx12AppendExecutionDetailUnlocked(session, std::move(detail));
		}

		static void Dx12AppendResourceBoundsExecutionDetailUnlocked(
			Dx12DebugInstrumentationSession& session,
			uint64_t shaderUid,
			const ResourceIndexOutOfBoundsMessage& message,
			const ResourceIndexOutOfBoundsMessage::DetailChunk* detailChunk,
			const ResourceIndexOutOfBoundsMessage::TracebackChunk* traceback,
			const char* formattedMessage) {
			Dx12InstrumentationExecutionDetail detail{};
			detail.severity = DebugInstrumentationDiagnosticSeverity::Warning;
			detail.kind = Dx12InstrumentationExecutionKind::ResourceIndexOutOfBounds;
			detail.shaderUid = shaderUid;
			detail.pipelineUid = traceback ? traceback->pipelineUid : 0;
			detail.sguid = message.sguid;
			detail.message = formattedMessage ? formattedMessage : "";
			detail.traceback = Dx12BuildTracebackDetail(traceback);
			detail.resourceBounds.hasDetail = detailChunk != nullptr;
			detail.resourceBounds.token = detailChunk ? detailChunk->token : 0;
			detail.resourceBounds.coordinate = detailChunk
				? std::array<uint32_t, 3>{ detailChunk->coordinate[0], detailChunk->coordinate[1], detailChunk->coordinate[2] }
				: std::array<uint32_t, 3>{ 0, 0, 0 };
			detail.resourceBounds.isTexture = message.isTexture != 0;
			detail.resourceBounds.isWrite = message.isWrite != 0;
			Dx12AppendExecutionDetailUnlocked(session, std::move(detail));
		}

		static void Dx12SetReShapeFeatureList(Dx12Device* impl, const FeatureListMessage& message) noexcept {
			std::vector<DebugInstrumentationFeature> features = reshape::ReShapeCollectFeatureDescriptors(impl->debugInstrumentation, message);

			uint32_t featureCount = 0;
			{
				std::lock_guard guard(impl->debugInstrumentation.mutex);
				impl->debugInstrumentation.features = std::move(features);
				impl->debugInstrumentation.featureQueryCompleted = true;
				impl->debugInstrumentation.capabilities.featureCount = static_cast<uint32_t>(impl->debugInstrumentation.features.size());
				featureCount = impl->debugInstrumentation.capabilities.featureCount;
			}

			char infoMessage[128] = {};
			sprintf_s(infoMessage,
				sizeof(infoMessage),
				"Feature discovery completed with %u backend feature(s).",
				featureCount);
			Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Info, infoMessage);
		}

		static void Dx12ProcessReShapeMessageStream(Dx12Device* impl, MessageStream& stream, MessageStream& requestStream) noexcept {
			const MessageSchema schema = stream.GetSchema();

			if (stream.Is<LogMessage>()) {
				ConstMessageStreamView<LogMessage> view(stream);
				for (auto it = view.GetIterator(); it; ++it) {
					Dx12AppendInstrumentationDiagnostic(impl, reshape::ReShapeMapDiagnosticSeverity(it->severity), it->message.View().data());
				}
				return;
			}

			if (schema == OrderedMessageSchema::GetSchema()) {
				ConstMessageStreamView<> view(stream);
				for (auto it = view.GetIterator(); it; ++it) {
					switch (it.GetID()) {
					case FeatureListMessage::kID:
						Dx12SetReShapeFeatureList(impl, *it.Get<FeatureListMessage>());
						break;
					case InstrumentationDiagnosticMessage::kID: {
						auto* message = it.Get<InstrumentationDiagnosticMessage>();
						if (!message) {
							break;
						}
						reshape::ReShapeAppendInstrumentationDiagnosticSummary(
							*message,
							[&](DebugInstrumentationDiagnosticSeverity severity, const char* diagnostic) {
								Dx12AppendInstrumentationDiagnostic(impl, severity, diagnostic);
							});
						break;
					}
					case PipelineNameMessage::kID: {
						auto* message = it.Get<PipelineNameMessage>();
						if (!message) {
							break;
						}

						std::lock_guard guard(impl->debugInstrumentation.mutex);
						reshape::ReShapeApplyPipelineNameMessageUnlocked(
							impl->debugInstrumentation,
							message->pipelineUID,
							message->type,
							message->name.View());
						break;
					}
					case ObjectStatesMessage::kID: {
						auto* message = it.Get<ObjectStatesMessage>();
						if (!message) {
							break;
						}

						std::lock_guard guard(impl->debugInstrumentation.mutex);
						reshape::ReShapeApplyObjectStatesMessageUnlocked(impl->debugInstrumentation, *message);
						break;
					}
					case ShaderUIDRangeMessage::kID: {
						auto* message = it.Get<ShaderUIDRangeMessage>();
						if (!message) {
							break;
						}

						std::lock_guard guard(impl->debugInstrumentation.mutex);
						for (uint32_t index = 0; index < message->shaderUID.count; ++index) {
							Dx12BindShaderUidToLocalBlobUnlocked(
								impl->debugInstrumentation,
								message->start + index,
								message->shaderUID[index]);
						}
						break;
					}
					case PipelineUIDRangeMessage::kID: {
						auto* message = it.Get<PipelineUIDRangeMessage>();
						if (!message) {
							break;
						}

						std::lock_guard guard(impl->debugInstrumentation.mutex);
						reshape::ReShapeApplyPipelineUidRangeMessageUnlocked(impl->debugInstrumentation, *message);
						break;
					}
					case PipelineStatusCollectionMessage::kID: {
						auto* message = it.Get<PipelineStatusCollectionMessage>();
						if (!message) {
							break;
						}

						std::lock_guard guard(impl->debugInstrumentation.mutex);
						reshape::ReShapeApplyPipelineStatusCollectionMessageUnlocked(impl->debugInstrumentation, *message);
						break;
					}
					case ShaderCodeMessage::kID: {
						auto* message = it.Get<ShaderCodeMessage>();
						if (!message) {
							break;
						}

						std::string effectiveEntryPoint;

						{
							std::lock_guard guard(impl->debugInstrumentation.mutex);
							Dx12ShaderIssueMetadata& metadata = impl->debugInstrumentation.shaderMetadata[message->shaderUID];
							metadata.requested = true;
							metadata.resolved = message->found != 0;
							metadata.nativeBinary = message->native != 0;
							metadata.hasDebugFiles = message->fileCount != 0;
							metadata.filePaths.clear();
							metadata.fileUids.clear();
							metadata.filePathsByUid.clear();
							metadata.fileContentsByUid.clear();
							const std::string entryPoint(message->entryPoint.View());
							if (!entryPoint.empty() && metadata.entryPoint != entryPoint) {
								metadata.entryPoint = entryPoint;
								impl->debugInstrumentation.issuesDirty = true;
							} else if (entryPoint.empty()) {
								Dx12ApplyLocalShaderEntryPointFallbackUnlocked(
									impl->debugInstrumentation,
									message->shaderUID,
									metadata);
							}
							effectiveEntryPoint = metadata.entryPoint;
							impl->debugInstrumentation.issuesDirty = true;
						}
						Dx12AppendShaderCodeInfo(
							impl,
							message->shaderUID,
							message->found != 0,
							message->native != 0,
							message->fileCount);
						Dx12AppendShaderEntryPointDiagnostic(
							impl,
							message->shaderUID,
							effectiveEntryPoint,
							message->found != 0,
							message->native != 0,
							message->fileCount);
						break;
					}
					case ShaderCodeFileMessage::kID: {
						auto* message = it.Get<ShaderCodeFileMessage>();
						if (!message) {
							break;
						}

						std::string filename(message->filename.View());
						const std::string sourceContents = message->poolCode != 0
							? std::string(message->code.View())
							: std::string{};
						const bool hadFilename = !filename.empty();
						if (!hadFilename) {
							filename = Dx12BuildSyntheticShaderSourcePath(message->shaderUID, message->fileUID);
						}

						{
							std::lock_guard guard(impl->debugInstrumentation.mutex);
							Dx12ShaderIssueMetadata& metadata = impl->debugInstrumentation.shaderMetadata[message->shaderUID];
							metadata.requested = true;
							metadata.resolved = true;
							metadata.hasDebugFiles = true;
							bool metadataChanged = false;
							auto pathIt = metadata.filePathsByUid.find(message->fileUID);
							if (pathIt == metadata.filePathsByUid.end() || pathIt->second != filename) {
								metadata.filePathsByUid[message->fileUID] = filename;
								metadataChanged = true;
							}
							if (std::find(metadata.fileUids.begin(), metadata.fileUids.end(), message->fileUID) == metadata.fileUids.end()) {
								metadata.fileUids.push_back(message->fileUID);
								metadataChanged = true;
							}
							if (!sourceContents.empty()) {
								auto contentsIt = metadata.fileContentsByUid.find(message->fileUID);
								if (contentsIt == metadata.fileContentsByUid.end() || contentsIt->second != sourceContents) {
									metadata.fileContentsByUid[message->fileUID] = sourceContents;
									metadataChanged = true;
								}
							}
							auto& filePaths = metadata.filePaths;
							if (std::find(filePaths.begin(), filePaths.end(), filename) == filePaths.end()) {
								filePaths.push_back(filename);
								metadataChanged = true;
							}
							impl->debugInstrumentation.issuesDirty = impl->debugInstrumentation.issuesDirty || metadataChanged;
						}
						if (!hadFilename) {
							Dx12AppendShaderCodeSyntheticFilenameInfo(
								impl,
								message->shaderUID,
								message->fileUID,
								filename,
								!sourceContents.empty());
						}
						Dx12AppendShaderCodeFileInfo(impl, message->shaderUID, message->fileUID, filename);
						break;
					}
					case SetGlobalInstrumentationMessage::kID: {
						std::lock_guard guard(impl->debugInstrumentation.mutex);
						reshape::ReShapeApplyGlobalInstrumentationMessageUnlocked(
							impl->debugInstrumentation,
							*it.Get<SetGlobalInstrumentationMessage>());
						break;
					}
					default:
						break;
					}
				}
				return;
			}

			if (stream.Is<ShaderSourceMappingMessage>()) {
				ConstMessageStreamView<ShaderSourceMappingMessage> view(stream);
				for (auto it = view.GetIterator(); it; ++it) {
					const bool hasUsableSourceMapping = it->shaderGUID != 0
						|| it->fileUID != kDx12InvalidShaderSourceFileUid
						|| !it->contents.Empty();
					uint32_t requestAttempts = 0;
					bool queuedRetry = false;
					uint64_t diagnosticShaderGuid = it->shaderGUID;
					uint32_t diagnosticFileUid = it->fileUID;
					uint32_t diagnosticLine = it->line;
					const char* diagnosticReason = nullptr;
					{
						std::lock_guard guard(impl->debugInstrumentation.mutex);
						Dx12ShaderSourceMappingMetadata& mapping = impl->debugInstrumentation.shaderSourceMappings[it->sguid];
						const bool hadUsableMapping = mapping.resolved
							&& (mapping.shaderGuid != 0
								|| mapping.fileUid != kDx12InvalidShaderSourceFileUid
								|| !mapping.sourceLine.empty());
						mapping.requested = true;
						if (hasUsableSourceMapping || !hadUsableMapping) {
							mapping.resolved = hasUsableSourceMapping;
							mapping.shaderGuid = it->shaderGUID;
							mapping.fileUid = it->fileUID;
							mapping.line = it->line;
							mapping.column = it->column;
							mapping.basicBlockId = it->basicBlockId;
							mapping.instructionIndex = it->instructionIndex;
							mapping.sourceLine.assign(it->contents.View());
							diagnosticReason = hasUsableSourceMapping
								? (it->fileUID == kDx12InvalidShaderSourceFileUid ? "source mapping resolved without file uid" : "source mapping resolved")
								: nullptr;
						} else {
							diagnosticReason = "ignored unresolved response; preserved existing mapping";
						}
						requestAttempts = mapping.requestAttempts;
						diagnosticShaderGuid = mapping.shaderGuid;
						diagnosticFileUid = mapping.fileUid;
						diagnosticLine = mapping.line;
						if (mapping.shaderGuid != 0) {
							Dx12ShaderIssueMetadata& metadata = impl->debugInstrumentation.shaderMetadata[mapping.shaderGuid];
							if (!metadata.requested) {
								impl->debugInstrumentation.pendingShaderCodeRequests.insert(mapping.shaderGuid);
							}
						}
						if (!hasUsableSourceMapping && !hadUsableMapping) {
							impl->debugInstrumentation.requestedShaderSourceMappings.erase(it->sguid);
							queuedRetry = mapping.requestAttempts < kDx12MaxShaderSourceMappingRequestAttempts;
							mapping.requested = !queuedRetry;
							if (queuedRetry) {
								impl->debugInstrumentation.pendingShaderSourceMappingRequests.insert(it->sguid);
							}
							diagnosticReason = queuedRetry ? "source mapping unresolved, retry queued" : "source mapping unresolved";
						}
						impl->debugInstrumentation.issuesDirty = true;
					}
					Dx12AppendShaderResolutionInfo(
						impl,
						it->sguid,
						diagnosticShaderGuid,
						diagnosticFileUid,
						diagnosticLine,
						requestAttempts,
						diagnosticReason ? diagnosticReason : "source mapping updated");
				}
				return;
			}

			if (stream.Is<ExecutionStackTraceMessage>()) {
				ConstMessageStreamView<ExecutionStackTraceMessage> view(stream);
				for (auto it = view.GetIterator(); it; ++it) {
					if (!it->rollingExecutionUID) {
						continue;
					}

					std::lock_guard guard(impl->debugInstrumentation.mutex);
					impl->debugInstrumentation.executionStacks[it->rollingExecutionUID] = std::string(it->stackTrace.View());
				}
				return;
			}

			if (stream.Is<DescriptorMismatchMessage>()) {
				ConstMessageStreamView<DescriptorMismatchMessage> view(stream);
				for (auto it = view.GetIterator(); it; ++it) {
					const DescriptorMismatchMessage* message = it.Get();
					const uint32_t chunkMask = Dx12GetChunkMask(*message);
					const uint8_t* chunkData = reinterpret_cast<const uint8_t*>(message) + sizeof(DescriptorMismatchMessage);
					const DescriptorMismatchMessage::DetailChunk* detailChunk = nullptr;
					const DescriptorMismatchMessage::TracebackChunk* traceback = nullptr;

					if (chunkMask & static_cast<uint32_t>(DescriptorMismatchMessage::Chunk::Detail)) {
						detailChunk = reinterpret_cast<const DescriptorMismatchMessage::DetailChunk*>(chunkData);
						chunkData += sizeof(DescriptorMismatchMessage::DetailChunk);
					}
					if (chunkMask & static_cast<uint32_t>(DescriptorMismatchMessage::Chunk::Traceback)) {
						traceback = reinterpret_cast<const DescriptorMismatchMessage::TracebackChunk*>(chunkData);
					}

					std::string formatted;
					{
						std::lock_guard guard(impl->debugInstrumentation.mutex);
						Dx12QueueShaderSourceMappingRequestUnlocked(impl->debugInstrumentation, message->sguid);
						uint64_t shaderUid = 0;
						auto mappingIt = impl->debugInstrumentation.shaderSourceMappings.find(message->sguid);
						if (mappingIt != impl->debugInstrumentation.shaderSourceMappings.end() && mappingIt->second.resolved) {
							shaderUid = mappingIt->second.shaderGuid;
						}
						formatted = Dx12FormatDescriptorMismatchMessage(impl->debugInstrumentation, *message, traceback);
						Dx12AppendDescriptorMismatchExecutionDetailUnlocked(
							impl->debugInstrumentation,
							shaderUid,
							*message,
							detailChunk,
							traceback,
							formatted.c_str());
						Dx12QueuePendingShaderIssueUnlocked(
							impl->debugInstrumentation,
							DebugInstrumentationDiagnosticSeverity::Error,
							shaderUid,
							traceback ? traceback->pipelineUid : 0,
							message->sguid,
							formatted.c_str(),
							traceback ? traceback->rollingExecutionUID : 0);
						if (traceback && traceback->pipelineUid != 0) {
							Dx12QueuePendingPipelineIssueUnlocked(
								impl->debugInstrumentation,
								DebugInstrumentationDiagnosticSeverity::Error,
								traceback->pipelineUid,
								formatted.c_str(),
								traceback->rollingExecutionUID);
						}
					}

					Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Error, formatted.c_str(), false);
				}
				return;
			}

			if (stream.Is<ResourceIndexOutOfBoundsMessage>()) {
				ConstMessageStreamView<ResourceIndexOutOfBoundsMessage> view(stream);
				for (auto it = view.GetIterator(); it; ++it) {
					const ResourceIndexOutOfBoundsMessage* message = it.Get();
					const uint32_t chunkMask = Dx12GetChunkMask(*message);
					const uint8_t* chunkData = reinterpret_cast<const uint8_t*>(message) + sizeof(ResourceIndexOutOfBoundsMessage);
					const ResourceIndexOutOfBoundsMessage::DetailChunk* detailChunk = nullptr;
					const ResourceIndexOutOfBoundsMessage::TracebackChunk* traceback = nullptr;

					if (chunkMask & static_cast<uint32_t>(ResourceIndexOutOfBoundsMessage::Chunk::Detail)) {
						detailChunk = reinterpret_cast<const ResourceIndexOutOfBoundsMessage::DetailChunk*>(chunkData);
						chunkData += sizeof(ResourceIndexOutOfBoundsMessage::DetailChunk);
					}
					if (chunkMask & static_cast<uint32_t>(ResourceIndexOutOfBoundsMessage::Chunk::Traceback)) {
						traceback = reinterpret_cast<const ResourceIndexOutOfBoundsMessage::TracebackChunk*>(chunkData);
					}

					std::string formatted;
					{
						std::lock_guard guard(impl->debugInstrumentation.mutex);
						Dx12QueueShaderSourceMappingRequestUnlocked(impl->debugInstrumentation, message->sguid);
						uint64_t shaderUid = 0;
						auto mappingIt = impl->debugInstrumentation.shaderSourceMappings.find(message->sguid);
						if (mappingIt != impl->debugInstrumentation.shaderSourceMappings.end() && mappingIt->second.resolved) {
							shaderUid = mappingIt->second.shaderGuid;
						}
						formatted = Dx12FormatResourceBoundsMessage(impl->debugInstrumentation, *message, traceback);
						Dx12AppendResourceBoundsExecutionDetailUnlocked(
							impl->debugInstrumentation,
							shaderUid,
							*message,
							detailChunk,
							traceback,
							formatted.c_str());
						Dx12QueuePendingShaderIssueUnlocked(
							impl->debugInstrumentation,
							DebugInstrumentationDiagnosticSeverity::Warning,
							shaderUid,
							traceback ? traceback->pipelineUid : 0,
							message->sguid,
							formatted.c_str(),
							traceback ? traceback->rollingExecutionUID : 0);
						if (traceback && traceback->pipelineUid != 0) {
							Dx12QueuePendingPipelineIssueUnlocked(
								impl->debugInstrumentation,
								DebugInstrumentationDiagnosticSeverity::Warning,
								traceback->pipelineUid,
								formatted.c_str(),
								traceback->rollingExecutionUID);
						}
					}

					Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Warning, formatted.c_str(), false);
				}
			}
		}

		static void Dx12EnsureReShapeFeatureList(Dx12Device* impl) noexcept {
			auto* runtime = Dx12GetReShapeRuntime(impl);
			if (!impl || !runtime || !runtime->bridge) {
				return;
			}

			bool shouldRefresh = false;
			{
				std::lock_guard guard(impl->debugInstrumentation.mutex);
				shouldRefresh = reshape::ReShapeShouldRefreshFeatureListUnlocked(impl->debugInstrumentation);
			}

			if (shouldRefresh) {
				(void)Dx12RefreshReShapeFeatures(impl);
			}
		}

		static void Dx12PollReShapeMessages(Dx12Device* impl) noexcept {
			auto* runtime = Dx12GetReShapeRuntime(impl);
			if (!runtime) {
				return;
			}
			static constexpr uint32_t kMaxPollRoundsPerCall = 2;
			static constexpr uint32_t kMaxShaderUidRangePerRound = 128;
			static constexpr uint32_t kMaxPipelineUidRangePerRound = 128;
			static constexpr size_t kMaxPipelineNamesPerRound = 64;
			static constexpr size_t kMaxPipelineStatusesPerRound = 64;
			{
				std::lock_guard guard(impl->debugInstrumentation.mutex);
				if (impl->debugInstrumentation.pollInProgress) {
					return;
				}
				impl->debugInstrumentation.pollInProgress = true;
			}

			struct PollScopeReset {
				Dx12DebugInstrumentationSession& session;
				~PollScopeReset() {
					std::lock_guard guard(session.mutex);
					session.pollInProgress = false;
				}
			} pollScopeReset{ impl->debugInstrumentation };

			bool shouldContinuePolling = true;
			uint32_t pollRound = 0;
			while (shouldContinuePolling && pollRound < kMaxPollRoundsPerCall) {
				++pollRound;
				shouldContinuePolling = false;
				MessageStream requestStream;
				bool issuedRequests = false;

				while (true) {
					MessageStream capturedStream;
					if (!runtime->TryDequeueCapturedStream(capturedStream)) {
						break;
					}

					Dx12ProcessReShapeMessageStream(impl, capturedStream, requestStream);
				}

				const uint32_t pendingOutputStreamCount = runtime->QueryOutputStreamCount();
				if (pendingOutputStreamCount != 0) {
					std::vector<MessageStream> streams(pendingOutputStreamCount);
					const uint32_t streamCount = runtime->ConsumeOutputStreams(streams.data(), pendingOutputStreamCount);

					for (uint32_t streamIndex = 0; streamIndex < streamCount; ++streamIndex) {
						MessageStream& stream = streams[streamIndex];
						Dx12ProcessReShapeMessageStream(impl, stream, requestStream);
						runtime->FreeOutputStream(stream);
					}
				}

				{
					std::lock_guard guard(impl->debugInstrumentation.mutex);
					Dx12RebuildInstrumentationIssuesUnlocked(impl->debugInstrumentation);
				}

				{
					std::lock_guard guard(impl->debugInstrumentation.mutex);
					reshape::ReShapeBuildCommonOrderedRequestsUnlocked(
						impl->debugInstrumentation,
						requestStream,
						kMaxPipelineNamesPerRound,
						kMaxPipelineStatusesPerRound,
						kMaxPipelineUidRangePerRound);

					const uint32_t knownShaderCount = impl->debugInstrumentation.knownShaderCount;
					const uint32_t enumeratedShaderCount = static_cast<uint32_t>(impl->debugInstrumentation.shaderOrder.size());
					if (knownShaderCount > enumeratedShaderCount) {
						auto* message = MessageStreamView<>(requestStream).Add<GetShaderUIDRangeMessage>();
						message->start = enumeratedShaderCount;
						message->limit = (std::min)(knownShaderCount - enumeratedShaderCount, kMaxShaderUidRangePerRound);
					}

					for (uint64_t shaderUid : impl->debugInstrumentation.pendingShaderCodeRequests) {
						auto* message = MessageStreamView<>(requestStream).Add<GetShaderCodeMessage>();
						message->shaderUID = shaderUid;
						message->poolCode = 1;
						message->deferred = 0;
						impl->debugInstrumentation.shaderMetadata[shaderUid].requested = true;
					}
					impl->debugInstrumentation.pendingShaderCodeRequests.clear();

					for (uint64_t sguid : impl->debugInstrumentation.pendingShaderSourceMappingRequests) {
						auto* message = MessageStreamView<>(requestStream).Add<GetShaderSourceMappingMessage>();
						message->sguid = sguid;
						impl->debugInstrumentation.requestedShaderSourceMappings.insert(sguid);
						auto& mapping = impl->debugInstrumentation.shaderSourceMappings[sguid];
						mapping.requested = true;
						++mapping.requestAttempts;
					}
					impl->debugInstrumentation.pendingShaderSourceMappingRequests.clear();
				}

				issuedRequests = requestStream.GetByteSize() != 0;
				if (issuedRequests) {
					const Result result = Dx12CommitReShapeMessages(impl, requestStream);
					shouldContinuePolling = IsOk(result);
				}
			}
		}

		static Result Dx12CommitReShapeMessages(Dx12Device* impl, MessageStream& stream) noexcept {
			const Result result = reshape::ReShapeCommitMessages(
				impl->debugInstrumentation,
				stream,
				[&](DebugInstrumentationDiagnosticSeverity severity, const char* diagnostic) {
					Dx12AppendInstrumentationDiagnostic(impl, severity, diagnostic);
				},
				[&]() {
					Dx12PollReShapeMessages(impl);
				});
			if (result != Result::Ok) {
				RHI_FAIL(result);
			}
			return result;
		}

		static Result Dx12RefreshReShapeFeatures(Dx12Device* impl) noexcept {
			return reshape::ReShapeRefreshFeatures(
				impl->debugInstrumentation,
				[&](MessageStream& requestStream) {
					return Dx12CommitReShapeMessages(impl, requestStream);
				},
				[&](DebugInstrumentationDiagnosticSeverity severity, const char* diagnostic) {
					Dx12AppendInstrumentationDiagnostic(impl, severity, diagnostic);
				});
		}

		static bool Dx12InitializeReShapeRuntime(Dx12Device* impl, const DeviceCreateInfo& ci) noexcept {
			Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Info, "Initializing GPU-Reshape DX12 runtime.");
			auto* runtime = new (std::nothrow) Dx12ReShapeRuntime();
			if (!runtime) {
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Error, "Failed to allocate GPU-Reshape runtime state.");
				return false;
			}

			runtime->module = Dx12LoadReShapeLayerModule();
			if (!runtime->module) {
				delete runtime;
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Error, "Failed to load GRS.Backends.DX12.Layer.dll. Ensure the ReShape layer is staged beside the executable.");
				return false;
			}

			runtime->createDeviceGPUOpen = reinterpret_cast<PFN_D3D12_CREATE_DEVICE_GPUOPEN>(GetProcAddress(runtime->module, "D3D12CreateDeviceGPUOpen"));
			if (!runtime->createDeviceGPUOpen) {
				FreeLibrary(runtime->module);
				delete runtime;
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Error, "Failed to resolve D3D12CreateDeviceGPUOpen from GRS.Backends.DX12.Layer.dll.");
				return false;
			}

			::Backend::EnvironmentInfo environmentInfo{};
			environmentInfo.device.applicationName = "BasicRenderer";
			environmentInfo.device.apiName = "D3D12";
			environmentInfo.memoryBridge = true;
			environmentInfo.loadPlugins = true;

			if (!runtime->environment.Install(environmentInfo)) {
				FreeLibrary(runtime->module);
				delete runtime;
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Error, "GPU-Reshape environment initialization failed. Check that the runtime layer and backend plugins are staged beside the executable.");
				return false;
			}

			if (auto startupContainer = runtime->environment.GetRegistry()->Get<::Backend::StartupContainer>()) {
				auto startupView = MessageStreamView<>(startupContainer->stream);
				auto* texelAddressingMessage = startupView.Add<SetTexelAddressingMessage>();
				texelAddressingMessage->enabled = ci.instrumentation.enableTexelAddressing ? 1u : 0u;
				Dx12AppendInstrumentationDiagnostic(
					impl,
					DebugInstrumentationDiagnosticSeverity::Info,
					ci.instrumentation.enableTexelAddressing
						? "GPU-Reshape startup config enabled texel addressing for the in-process BasicRHI runtime."
						: "GPU-Reshape startup config disabled texel addressing for the in-process BasicRHI runtime.");

				auto* externalReferenceMessage = startupView.Add<SetUseShaderExternalReferenceMessage>();
				externalReferenceMessage->enabled = 1;
				Dx12AppendInstrumentationDiagnostic(
					impl,
					DebugInstrumentationDiagnosticSeverity::Info,
					"GPU-Reshape startup config enabled external shader references for metadata queries.");

				std::vector<std::string> pdbSearchRoots;
				const std::filesystem::path executableDirectory = std::filesystem::path(Dx12GetExecutableDirectory());
				Dx12AppendUniqueExistingDirectory(pdbSearchRoots, executableDirectory / "CompiledShaders");
				{
					std::error_code error;
					const std::filesystem::path currentDirectory = std::filesystem::current_path(error);
					if (!error) {
						Dx12AppendUniqueExistingDirectory(pdbSearchRoots, currentDirectory / "CompiledShaders");
					}
				}

				if (!pdbSearchRoots.empty()) {
					auto* pdbConfigMessage = startupView.Add<SetPDBConfigMessage>();
					pdbConfigMessage->pathCount = static_cast<uint32_t>(pdbSearchRoots.size());
					pdbConfigMessage->recursive = 0;

					for (uint32_t index = 0; index < pdbSearchRoots.size(); ++index) {
						auto* pdbPathMessage = startupView.Add<SetPDBPathMessage>(SetPDBPathMessage::AllocationInfo{
							.pathLength = pdbSearchRoots[index].size()
						});
						pdbPathMessage->index = index;
						pdbPathMessage->path.Set(pdbSearchRoots[index]);
					}

					auto* indexPdbPathsMessage = startupView.Add<IndexPDPathsMessage>();
					indexPdbPathsMessage->ignore = 0;

					for (const std::string& path : pdbSearchRoots) {
						std::string diagnostic = "GPU-Reshape startup config added PDB search root: ";
						diagnostic += path;
						Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Info, diagnostic.c_str());
					}
				} else {
					Dx12AppendInstrumentationDiagnostic(
						impl,
						DebugInstrumentationDiagnosticSeverity::Warning,
						"GPU-Reshape startup config did not find a CompiledShaders directory to index for external PDB lookup.");
				}
			}

			runtime->bridge = runtime->environment.GetRegistry()->Get<IBridge>();
			if (!runtime->bridge) {
				FreeLibrary(runtime->module);
				delete runtime;
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Error, "GPU-Reshape bridge initialization failed.");
				return false;
			}

			runtime->bridgeTap = ComRef<IBridgeListener>(new (std::nothrow) Dx12ReShapeBridgeTap(runtime));
			if (!runtime->bridgeTap) {
				FreeLibrary(runtime->module);
				delete runtime;
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Error, "Failed to allocate GPU-Reshape bridge tap for in-process message capture.");
				return false;
			}

			runtime->RegisterBridgeTap();

			D3D12_DEVICE_GPUOPEN_GPU_RESHAPE_INFO gpuOpenInfo{};
			gpuOpenInfo.registry = runtime->environment.GetRegistry();

			Microsoft::WRL::ComPtr<ID3D12Device10> reshapeDevice;
			const HRESULT hr = runtime->createDeviceGPUOpen(
				impl->adapter.Get(),
				D3D_FEATURE_LEVEL_12_0,
				IID_PPV_ARGS(&reshapeDevice),
				&gpuOpenInfo);
			if (FAILED(hr)) {
				runtime->DeregisterBridgeTap();
				FreeLibrary(runtime->module);
				delete runtime;
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Error, "GPU-Reshape failed to wrap the D3D12 device. Falling back to an uninstrumented device.");
				return false;
			}

			{
				std::lock_guard guard(impl->debugInstrumentation.mutex);
				impl->debugInstrumentation.runtime = runtime;
				impl->debugInstrumentation.state.active = true;
				impl->debugInstrumentation.featureQueryAttempts = 0;
				impl->debugInstrumentation.featureQueryCompleted = false;
				impl->debugInstrumentation.capabilities.installSupported = false;
				impl->debugInstrumentation.capabilities.globalInstrumentationSupported = true;
				impl->debugInstrumentation.capabilities.shaderInstrumentationSupported = false;
				impl->debugInstrumentation.capabilities.pipelineInstrumentationSupported = true;
				impl->debugInstrumentation.capabilities.synchronousRecordingSupported = true;
			}

			impl->pNativeDevice = reshapeDevice;
			Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Info, "GPU-Reshape wrapped the D3D12 device successfully.");

			MessageStream configStream;
			auto* configMessage = MessageStreamView<>(configStream).Add<SetApplicationInstrumentationConfigMessage>();
			configMessage->synchronousRecording = ci.instrumentation.enableSynchronousRecording;
			MessageStream zeroMaskSpecializationStream;
			Dx12BuildDefaultInstrumentationSpecialization(zeroMaskSpecializationStream);
			auto* zeroMaskMessage = MessageStreamView<>(configStream).Add<SetGlobalInstrumentationMessage>(SetGlobalInstrumentationMessage::AllocationInfo{
				.specializationByteSize = zeroMaskSpecializationStream.GetByteSize()
			});
			zeroMaskMessage->featureBitSet = 0;
			zeroMaskMessage->specialization.Set(zeroMaskSpecializationStream);
			if (Dx12CommitReShapeMessages(impl, configStream) != Result::Ok) {
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Warning, "GPU-Reshape startup instrumentation configuration did not complete cleanly; the backend may not have honored the default zero feature mask.");
			}

			if (Dx12RefreshReShapeFeatures(impl) != Result::Ok) {
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Warning, "GPU-Reshape feature discovery failed.");
			}

			if (impl->debugInstrumentation.features.empty()) {
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Warning, "GPU-Reshape initialized, but no backend instrumentation features were discovered.");
			}

			return true;
		}

		static void Dx12ShutdownReShapeRuntime(Dx12Device* impl) noexcept {
			if (!impl) {
				return;
			}

			auto* runtime = Dx12GetReShapeRuntime(impl);
			if (!runtime) {
				return;
			}

			Dx12PollReShapeMessages(impl);
			runtime->DeregisterBridgeTap();
			if (runtime->module) {
				FreeLibrary(runtime->module);
				runtime->module = nullptr;
			}
			delete runtime;
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			impl->debugInstrumentation.runtime = nullptr;
			impl->debugInstrumentation.state.active = false;
			impl->debugInstrumentation.featureQueryCompleted = false;
		}
		#else
		static void Dx12PollReShapeMessages(Dx12Device*) noexcept {
		}

		static Result Dx12RefreshReShapeFeatures(Dx12Device*) noexcept {
			return Result::Unsupported;
		}

		static void Dx12EnsureReShapeFeatureList(Dx12Device*) noexcept {
		}

		static bool Dx12InitializeReShapeRuntime(Dx12Device*, const DeviceCreateInfo&) noexcept {
			return false;
		}

		static void Dx12ShutdownReShapeRuntime(Dx12Device*) noexcept {
		}
		#endif

		static void Dx12InitializeDebugInstrumentation(Dx12Device* impl, const DeviceCreateInfo& ci) noexcept {
			if (!impl) {
				return;
			}

			auto& instrumentation = impl->debugInstrumentation;
			instrumentation.state.requested = ci.instrumentation.enableRuntimeInstrumentation;
			instrumentation.state.active = false;
			instrumentation.state.synchronousRecording = ci.instrumentation.enableSynchronousRecording;
			instrumentation.state.texelAddressingEnabled = ci.instrumentation.enableTexelAddressing;
			instrumentation.state.globalFeatureMask = 0;
			instrumentation.capabilities.backendBuildEnabled = BASICRHI_ENABLE_RESHAPE != 0;
			instrumentation.capabilities.installSupported = false;
			instrumentation.capabilities.globalInstrumentationSupported = ci.instrumentation.enableRuntimeInstrumentation && (BASICRHI_ENABLE_RESHAPE != 0);
			instrumentation.capabilities.shaderInstrumentationSupported = false;
			instrumentation.capabilities.pipelineInstrumentationSupported = ci.instrumentation.enableRuntimeInstrumentation && (BASICRHI_ENABLE_RESHAPE != 0);
			instrumentation.capabilities.synchronousRecordingSupported = ci.instrumentation.enableRuntimeInstrumentation && (BASICRHI_ENABLE_RESHAPE != 0);
			instrumentation.capabilities.featureCount = 0;

			if (!instrumentation.state.requested) {
				return;
			}

		#if !BASICRHI_ENABLE_RESHAPE
			Dx12AppendInstrumentationDiagnostic(
				impl,
				DebugInstrumentationDiagnosticSeverity::Warning,
				"Runtime instrumentation was requested, but BasicRHI was built without BASICRHI_ENABLE_RESHAPE. Instrumentation remains inactive.");
		#endif
		}

		static void d_checkDebugMessages(Device* d) noexcept {
			if (!d) {
				return;
			}
			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl || !impl->pNativeDevice) {
				return;
			}
			Dx12PollReShapeMessages(impl);
			LogDredData();
		}

		static Result d_getDebugInstrumentationCapabilities(const Device* d, DebugInstrumentationCapabilities& out) noexcept {
			if (!d) {
				RHI_FAIL(Result::InvalidArgument);
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}

			Dx12EnsureReShapeFeatureList(impl);
			Dx12PollReShapeMessages(impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			out = impl->debugInstrumentation.capabilities;
			out.featureCount = static_cast<uint32_t>(impl->debugInstrumentation.features.size());
			return Result::Ok;
		}

		static Result d_getDebugInstrumentationState(const Device* d, DebugInstrumentationState& out) noexcept {
			if (!d) {
				RHI_FAIL(Result::InvalidArgument);
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}

			Dx12EnsureReShapeFeatureList(impl);
			Dx12PollReShapeMessages(impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			out = impl->debugInstrumentation.state;
			return Result::Ok;
		}

		static uint32_t d_getDebugInstrumentationFeatureCount(const Device* d) noexcept {
			if (!d) {
				return 0;
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				return 0;
			}

			Dx12EnsureReShapeFeatureList(impl);
			Dx12PollReShapeMessages(impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			return static_cast<uint32_t>(impl->debugInstrumentation.features.size());
		}

		static Result d_copyDebugInstrumentationFeatures(const Device* d,
			uint32_t first,
			DebugInstrumentationFeature* outFeatures,
			uint32_t capacity,
			uint32_t* copied) noexcept {
			if (copied) {
				*copied = 0;
			}

			if (!d) {
				RHI_FAIL(Result::InvalidArgument);
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}

			Dx12EnsureReShapeFeatureList(impl);
			Dx12PollReShapeMessages(impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			const auto& features = impl->debugInstrumentation.features;
			if (first >= features.size() || capacity == 0 || !outFeatures) {
				return Result::Ok;
			}

			const uint32_t available = static_cast<uint32_t>(features.size() - first);
			const uint32_t toCopy = (std::min)(capacity, available);
			for (uint32_t index = 0; index < toCopy; ++index) {
				outFeatures[index] = features[first + index];
			}

			if (copied) {
				*copied = toCopy;
			}
			return Result::Ok;
		}

		static uint32_t d_getDebugInstrumentationPipelineCount(const Device* d) noexcept {
			if (!d) {
				return 0;
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				return 0;
			}

			Dx12EnsureReShapePipelineInventory(impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			return static_cast<uint32_t>(impl->debugInstrumentation.pipelineOrder.size());
		}

		static Result d_copyDebugInstrumentationPipelines(const Device* d,
			uint32_t first,
			DebugInstrumentationPipeline* outPipelines,
			uint32_t capacity,
			uint32_t* copied) noexcept {
			if (copied) {
				*copied = 0;
			}

			if (!d) {
				RHI_FAIL(Result::InvalidArgument);
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}

			Dx12EnsureReShapePipelineInventory(impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			const auto& pipelineOrder = impl->debugInstrumentation.pipelineOrder;
			if (first >= pipelineOrder.size() || capacity == 0 || !outPipelines) {
				return Result::Ok;
			}

			const uint32_t available = static_cast<uint32_t>(pipelineOrder.size() - first);
			const uint32_t toCopy = (std::min)(capacity, available);
			for (uint32_t index = 0; index < toCopy; ++index) {
				const uint64_t pipelineUid = pipelineOrder[first + index];
				DebugInstrumentationPipeline pipeline{};
				pipeline.pipelineUid = pipelineUid;
				auto metadataIt = impl->debugInstrumentation.pipelines.find(pipelineUid);
				if (metadataIt != impl->debugInstrumentation.pipelines.end()) {
					const auto& metadata = metadataIt->second;
					pipeline.kind = metadata.kind;
					pipeline.active = metadata.active;
					pipeline.instrumented = metadata.instrumented;
					pipeline.explicitlyInstrumented = metadata.explicitlyInstrumented;
					pipeline.explicitFeatureMask = metadata.explicitFeatureMask;
					Dx12CopyDebugString(pipeline.label, sizeof(pipeline.label), metadata.label.c_str());
					Dx12CopyDebugString(pipeline.lastPassName, sizeof(pipeline.lastPassName), metadata.lastPassName.c_str());
				}
				outPipelines[index] = pipeline;
			}

			if (copied) {
				*copied = toCopy;
			}
			return Result::Ok;
		}

		static uint32_t d_getDebugInstrumentationPipelineUsageCount(const Device* d) noexcept {
			if (!d) {
				return 0;
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				return 0;
			}

			Dx12EnsureReShapePipelineInventory(impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			return static_cast<uint32_t>(impl->debugInstrumentation.pipelineUsages.size());
		}

		static Result d_copyDebugInstrumentationPipelineUsages(const Device* d,
			uint32_t first,
			DebugInstrumentationPipelineUsage* outUsages,
			uint32_t capacity,
			uint32_t* copied) noexcept {
			if (copied) {
				*copied = 0;
			}

			if (!d) {
				RHI_FAIL(Result::InvalidArgument);
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}

			Dx12EnsureReShapePipelineInventory(impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			const auto& usages = impl->debugInstrumentation.pipelineUsages;
			if (first >= usages.size() || capacity == 0 || !outUsages) {
				return Result::Ok;
			}

			const uint32_t available = static_cast<uint32_t>(usages.size() - first);
			const uint32_t toCopy = (std::min)(capacity, available);
			for (uint32_t index = 0; index < toCopy; ++index) {
				DebugInstrumentationPipelineUsage usage{};
				usage.pipelineUid = usages[first + index].pipelineUid;
				Dx12CopyDebugString(usage.techniquePath, sizeof(usage.techniquePath), usages[first + index].techniquePath.c_str());
				Dx12CopyDebugString(usage.passName, sizeof(usage.passName), usages[first + index].passName.c_str());
				outUsages[index] = usage;
			}

			if (copied) {
				*copied = toCopy;
			}
			return Result::Ok;
		}

		static uint32_t d_getDebugInstrumentationDiagnosticCount(const Device* d) noexcept {
			if (!d) {
				return 0;
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				return 0;
			}

			Dx12PollReShapeMessages(impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			return static_cast<uint32_t>(impl->debugInstrumentation.diagnostics.size());
		}

		static Result d_copyDebugInstrumentationDiagnostics(const Device* d,
			uint32_t first,
			DebugInstrumentationDiagnostic* outDiagnostics,
			uint32_t capacity,
			uint32_t* copied) noexcept {
			if (copied) {
				*copied = 0;
			}

			if (!d) {
				RHI_FAIL(Result::InvalidArgument);
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}

			Dx12PollReShapeMessages(impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			const auto& diagnostics = impl->debugInstrumentation.diagnostics;
			if (first >= diagnostics.size() || capacity == 0 || !outDiagnostics) {
				return Result::Ok;
			}

			const uint32_t available = static_cast<uint32_t>(diagnostics.size() - first);
			const uint32_t toCopy = (std::min)(capacity, available);
			for (uint32_t index = 0; index < toCopy; ++index) {
				outDiagnostics[index] = diagnostics[first + index];
			}

			if (copied) {
				*copied = toCopy;
			}
			return Result::Ok;
		}

		static uint32_t d_getDebugInstrumentationIssueCount(const Device* d) noexcept {
			if (!d) {
				return 0;
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				return 0;
			}

			Dx12PollReShapeMessages(impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			Dx12RebuildInstrumentationIssuesUnlocked(impl->debugInstrumentation);
			return static_cast<uint32_t>(impl->debugInstrumentation.issues.size());
		}

		static Result d_copyDebugInstrumentationIssues(const Device* d,
			uint32_t first,
			DebugInstrumentationIssue* outIssues,
			uint32_t capacity,
			uint32_t* copied) noexcept {
			if (copied) {
				*copied = 0;
			}

			if (!d) {
				RHI_FAIL(Result::InvalidArgument);
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}

			Dx12PollReShapeMessages(impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			Dx12RebuildInstrumentationIssuesUnlocked(impl->debugInstrumentation);
			const auto& issues = impl->debugInstrumentation.issues;
			if (first >= issues.size() || capacity == 0 || !outIssues) {
				return Result::Ok;
			}

			const uint32_t available = static_cast<uint32_t>(issues.size() - first);
			const uint32_t toCopy = (std::min)(capacity, available);
			for (uint32_t index = 0; index < toCopy; ++index) {
				outIssues[index] = issues[first + index];
			}

			if (copied) {
				*copied = toCopy;
			}
			return Result::Ok;
		}

		static Result d_setDebugGlobalInstrumentationMask(Device* d, uint64_t featureMask) noexcept {
			if (!d) {
				RHI_FAIL(Result::InvalidArgument);
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}

			if (!impl->debugInstrumentation.state.active) {
				RHI_FAIL(Result::Unsupported);
			}

			{
				char message[128] = {};
				std::snprintf(
					message,
					sizeof(message),
					"GPU-Reshape SetGlobalInstrumentationMask requested featureMask=0x%016llX",
					static_cast<unsigned long long>(featureMask));
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Info, message);
			}

			{
				std::lock_guard guard(impl->debugInstrumentation.mutex);
				impl->debugInstrumentation.explicitGlobalFeatureMaskConfigured = true;
				impl->debugInstrumentation.defaultDescriptorMaskApplied = true;
			}

			#if BASICRHI_ENABLE_RESHAPE
			MessageStream stream;
			MessageStream specializationStream;
			Dx12BuildDefaultInstrumentationSpecialization(specializationStream);
			auto* message = MessageStreamView<>(stream).Add<SetGlobalInstrumentationMessage>(SetGlobalInstrumentationMessage::AllocationInfo{
				.specializationByteSize = specializationStream.GetByteSize()
			});
			message->featureBitSet = featureMask;
			message->specialization.Set(specializationStream);

			if (Dx12CommitReShapeMessages(impl, stream) != Result::Ok) {
				RHI_FAIL(Result::Failed);
			}
			#else
			(void)featureMask;
			RHI_FAIL(Result::Unsupported);
			#endif

			{
				std::lock_guard guard(impl->debugInstrumentation.mutex);
				impl->debugInstrumentation.state.globalFeatureMask = featureMask;
			}
			Dx12AppendInstrumentationDiagnostic(
				impl,
				DebugInstrumentationDiagnosticSeverity::Info,
				"GPU-Reshape SetGlobalInstrumentationMask completed.");
			return Result::Ok;
		}

		static Result d_setDebugPipelineInstrumentationMask(Device* d, uint64_t pipelineUid, uint64_t featureMask) noexcept {
			if (!d || pipelineUid == 0) {
				RHI_FAIL(Result::InvalidArgument);
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}

			if (!impl->debugInstrumentation.state.active) {
				RHI_FAIL(Result::Unsupported);
			}

			{
				char message[192] = {};
				std::snprintf(
					message,
					sizeof(message),
					"GPU-Reshape SetPipelineInstrumentationMask requested pipeline=%llu featureMask=0x%016llX",
					static_cast<unsigned long long>(pipelineUid),
					static_cast<unsigned long long>(featureMask));
				Dx12AppendInstrumentationDiagnostic(impl, DebugInstrumentationDiagnosticSeverity::Info, message);
			}

			#if BASICRHI_ENABLE_RESHAPE
			MessageStream stream;
			MessageStream specializationStream;
			Dx12BuildDefaultInstrumentationSpecialization(specializationStream);
			auto* message = MessageStreamView<>(stream).Add<SetPipelineInstrumentationMessage>(SetPipelineInstrumentationMessage::AllocationInfo{
				.specializationByteSize = specializationStream.GetByteSize()
			});
			message->pipelineUID = pipelineUid;
			message->featureBitSet = featureMask;
			message->specialization.Set(specializationStream);

			if (Dx12CommitReShapeMessages(impl, stream) != Result::Ok) {
				RHI_FAIL(Result::Failed);
			}
			#else
			(void)featureMask;
			RHI_FAIL(Result::Unsupported);
			#endif

			{
				std::lock_guard guard(impl->debugInstrumentation.mutex);
				auto& metadata = Dx12GetOrCreatePipelineMetadataUnlocked(impl->debugInstrumentation, pipelineUid);
				metadata.explicitlyInstrumented = featureMask != 0;
				metadata.explicitFeatureMask = featureMask;
				impl->debugInstrumentation.pendingPipelineStatusRequests.insert(pipelineUid);
			}
			Dx12AppendInstrumentationDiagnostic(
				impl,
				DebugInstrumentationDiagnosticSeverity::Info,
				"GPU-Reshape SetPipelineInstrumentationMask completed.");
			return Result::Ok;
		}

		static Result d_setDebugSynchronousRecording(Device* d, bool enabled) noexcept {
			if (!d) {
				RHI_FAIL(Result::InvalidArgument);
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}

			if (!impl->debugInstrumentation.state.active) {
				RHI_FAIL(Result::Unsupported);
			}

			#if BASICRHI_ENABLE_RESHAPE
			MessageStream stream;
			auto* message = MessageStreamView<>(stream).Add<SetApplicationInstrumentationConfigMessage>();
			message->synchronousRecording = enabled;

			if (Dx12CommitReShapeMessages(impl, stream) != Result::Ok) {
				RHI_FAIL(Result::Failed);
			}
			#else
			(void)enabled;
			RHI_FAIL(Result::Unsupported);
			#endif

			std::lock_guard guard(impl->debugInstrumentation.mutex);
			impl->debugInstrumentation.state.synchronousRecording = enabled;
			return Result::Ok;
		}

		static Result d_setDebugTexelAddressing(Device* d, bool enabled) noexcept {
			if (!d) {
				RHI_FAIL(Result::InvalidArgument);
			}

			auto* impl = static_cast<Dx12Device*>(d->impl);
			if (!impl) {
				RHI_FAIL(Result::InvalidArgument);
			}
			(void)enabled;
			Dx12AppendInstrumentationDiagnostic(
				impl,
				DebugInstrumentationDiagnosticSeverity::Warning,
				"Texel addressing selects the GPU-Reshape initialization/concurrency feature set at device creation. Change the startup setting and recreate the device to apply a different mode.",
				false);
			RHI_FAIL(Result::Unsupported);
		}

		static Result q_signal(Queue* q, const TimelinePoint& p) noexcept {
			auto* qs = dx12_detail::QState(q);
			auto* dev = qs->dev;
			if (!dev) {
				RHI_FAIL(Result::InvalidArgument);
			}
			auto* TL = dev->timelines.get(p.t); if (!TL) {
				BreakIfDebugging();
				return Result::InvalidArgument;
			}
			// Catch invalid signals early - these are almost always bugs.
			// Break here to get a callstack showing who triggered this.
			if (p.value == 0 || p.value == UINT64_MAX) {
				spdlog::error(
					"q_signal: attempted to signal timeline(index={}, gen={}) with "
					"invalid value {}. This will violate monotonic ordering if the timeline "
					"has ever been signaled before. Break here to inspect callstack.",
					p.t.index, p.t.generation, p.value);
				BreakIfDebugging();
				return Result::InvalidArgument;
			}
			const uint64_t completedBefore = TL->fence ? TL->fence->GetCompletedValue() : 0;
			if (completedBefore == UINT64_MAX) {
				Dx12LogTimelineHistory("q_signal saw UINT64_MAX before signal", p.t, *TL, completedBefore);
				LogDredData();
				return Result::InvalidArgument;
			}
			if (!Dx12SignalRises("q_signal", p, *TL)) {
				return Result::InvalidArgument;
			}
			Dx12NoteTimelineQueueRef(qs->dev, qs, *TL, p.value, false);
			const HRESULT hr = qs->pNativeQueue->Signal(TL->fence.Get(), p.value);
			if (FAILED(hr)) {
				return Result::Failed;
			}
			Dx12RecordTimelineSignal(*TL, *q, p.value, completedBefore, 0, "q_signal");
			// Unlocked (a diagnostic): taking the queue's lock here would reorder this thread against the queue's submitters.
			if (qs->submitLog)
				qs->submitLog->Note("signal", 0, {}, std::span<const TimelinePoint>(&p, 1));
			return Result::Ok;
		}

		static Result q_wait(Queue* q, const TimelinePoint& p) noexcept {
			auto* qs = dx12_detail::QState(q);
			auto* dev = qs->dev; if (!dev) {
				RHI_FAIL(Result::InvalidArgument);
			}
			auto* TL = dev->timelines.get(p.t); if (!TL) {
				RHI_FAIL(Result::InvalidArgument);
			}
			if (p.value == 0 || p.value == UINT64_MAX) {
				spdlog::error(
					"q_wait rejected invalid timeline value: timeline(index={}, gen={}, name='{}') value={}",
					p.t.index,
					p.t.generation,
					TL->debugName,
					p.value);
				return Result::InvalidArgument;
			}
			const uint64_t completedBefore = TL->fence ? TL->fence->GetCompletedValue() : 0;
			Dx12RecordTimelineWait(*TL, *q, p.value, completedBefore, "q_wait");
			Dx12NoteTimelineQueueRef(qs->dev, qs, *TL, p.value, true);
			if (completedBefore == UINT64_MAX) {
				Dx12LogTimelineHistory("q_wait saw UINT64_MAX before wait", p.t, *TL, completedBefore);
				LogDredData();
				return Result::InvalidArgument;
			}
			// Unlocked (a diagnostic): taking the queue's lock here would reorder this thread against the queue's submitters.
			if (qs->submitLog)
				qs->submitLog->Note("wait", 0, std::span<const TimelinePoint>(&p, 1), {});
			return SUCCEEDED(qs->pNativeQueue->Wait(TL->fence.Get(), p.value)) ? Result::Ok : Result::Failed;
		}

		static Result q_updateBufferTiles(Queue* q, const BufferTileRun& run) noexcept {
			auto* qs = dx12_detail::QState(q);
			auto* dev = qs->dev;
			auto* buffer = dev ? dev->resources.get(run.buffer) : nullptr;
			constexpr uint64_t kTile = D3D12_TILED_RESOURCE_TILE_SIZE_IN_BYTES;
			static_assert(kTile == kBufferTileBytes);
			// A run past the buffer or the heap is undefined in the driver: refuse it here. The last tile may be cut by the buffer's end.
			if (!buffer || buffer->kind != Dx12ResourceKind::Buffer || buffer->packed || run.sizeBytes == 0 || run.offset % kTile || run.sizeBytes % kTile ||
				run.heapOffset % kTile || run.offset + run.sizeBytes > (buffer->buf.size + kTile - 1) / kTile * kTile) {
				RHI_FAIL(Result::InvalidArgument);
			}
			ID3D12Heap* heap = nullptr;
			if (run.heap.valid()) {
				auto* H = dev->heaps.get(run.heap);
				if (!H || !H->heap || run.heapOffset + run.sizeBytes > H->size) {
					RHI_FAIL(Result::InvalidArgument);
				}
				heap = H->heap.Get();
			}
			ZoneScopedN("RHI.DX12.UpdateTileMappings");
			ZoneValue(run.sizeBytes);
			const UINT tiles = static_cast<UINT>(run.sizeBytes / kTile);
			const D3D12_TILED_RESOURCE_COORDINATE start{ static_cast<UINT>(run.offset / kTile), 0, 0, 0 };
			const D3D12_TILE_REGION_SIZE region{ tiles, FALSE, 0, 0, 0 };
			const D3D12_TILE_RANGE_FLAGS flags = heap ? D3D12_TILE_RANGE_FLAG_NONE : D3D12_TILE_RANGE_FLAG_NULL;
			const UINT heapStart = static_cast<UINT>(run.heapOffset / kTile);
			qs->pNativeQueue->UpdateTileMappings(buffer->res.Get(), 1, &start, &region, heap, 1, &flags, heap ? &heapStart : nullptr, &tiles,
				D3D12_TILE_MAPPING_FLAG_NONE);
			return Result::Ok;
		}

		static void q_setName(Queue* q, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* qs = dx12_detail::QState(q);
			if (!qs || !qs->pNativeQueue) {
				BreakIfDebugging();
				return;
			}
			std::wstring w(n, n + ::strlen(n));
			qs->pNativeQueue->SetName(w.c_str());
#if BASICRHI_ENABLE_TRACY_GPU_PROFILING
			if (qs->tracyGpuContext) {
				auto* context = static_cast<tracy::D3D12QueueCtx*>(qs->tracyGpuContext);
				context->Name(n, static_cast<uint16_t>((std::min)(::strlen(n), size_t{ UINT16_MAX })));
			}
#endif
		}

		static void Dx12DestroyTracyGpuContext(Dx12QueueState& queueState) noexcept {
#if BASICRHI_ENABLE_TRACY_GPU_PROFILING
			if (queueState.tracyGpuContext) {
				TracyD3D12Destroy(static_cast<tracy::D3D12QueueCtx*>(queueState.tracyGpuContext));
				queueState.tracyGpuContext = nullptr;
			}
#else
			(void)queueState;
#endif
		}

		static Result q_initializeTracyGpuContext(Queue* queue, const char* name) noexcept {
#if BASICRHI_ENABLE_TRACY_GPU_PROFILING
			auto* queueState = dx12_detail::QState(queue);
			if (!queueState || !queueState->dev || !queueState->pNativeQueue) {
				return Result::InvalidArgument;
			}
			if (queueState->tracyGpuContext) {
				if (name) {
					static_cast<tracy::D3D12QueueCtx*>(queueState->tracyGpuContext)->Name(
						name,
						static_cast<uint16_t>((std::min)(::strlen(name), size_t{ UINT16_MAX })));
				}
				return Result::Ok;
			}

			if (queueState->pNativeQueue->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_COPY) {
				D3D12_FEATURE_DATA_D3D12_OPTIONS3 options{};
				if (FAILED(queueState->dev->pNativeDevice->CheckFeatureSupport(
					D3D12_FEATURE_D3D12_OPTIONS3, &options, sizeof(options))) ||
					options.CopyQueueTimestampQueriesSupported == FALSE) {
					spdlog::warn("Tracy GPU profiling is unavailable on this D3D12 copy queue.");
					return Result::Unsupported;
				}
			}

			auto* context = TracyD3D12Context(
				queueState->dev->pNativeDevice.Get(),
				queueState->pNativeQueue.Get());
			if (!context) {
				return Result::Failed;
			}
			queueState->tracyGpuContext = context;
			if (name) {
				context->Name(name, static_cast<uint16_t>((std::min)(::strlen(name), size_t{ UINT16_MAX })));
			}
			return Result::Ok;
#else
			(void)queue;
			(void)name;
			return Result::Unsupported;
#endif
		}

		static bool q_hasTracyGpuContext(const Queue* queue) noexcept {
			const auto* queueState = dx12_detail::QState(queue);
			return queueState && queueState->tracyGpuContext;
		}

		static void q_tracyGpuFrameBegin(Queue* queue, CommandList* firstCommandList) noexcept {
			(void)firstCommandList;
#if BASICRHI_ENABLE_TRACY_GPU_PROFILING
			auto* queueState = dx12_detail::QState(queue);
			if (!queueState || !queueState->tracyGpuContext) {
				return;
			}
			auto* context = static_cast<tracy::D3D12QueueCtx*>(queueState->tracyGpuContext);
			context->Collect();
#else
			(void)queue;
#endif
		}

		// ---------------- CommandList vtable funcs ----------------

		static inline UINT MipDim(UINT base, UINT mip) {
			return (std::max)(1u, base >> mip);
		}

		static inline UINT CalcSubresourceFor(const Dx12Resource& T, UINT mip, UINT arraySlice) {
			// PlaneSlice = 0 (non-planar). TODO: support planar formats
			return D3D12CalcSubresource(mip, arraySlice, 0, T.tex.mips, T.tex.arraySize);
		}

		// A buffer-texture copy's subresource and its placed footprint's format. A colour texture copies its own format from its
		// one plane. A depth or depth-stencil texture copies one plane (BufferTextureCopyFootprint::plane): depth or stencil, each
		// its own subresource, in the footprint format the device gives for it (GetCopyableFootprints), not the texture's.
		static void DxBufferCopyLocation(Dx12Device& impl, const Dx12Resource& T, const BufferTextureCopyFootprint& r, UINT& subresource, DXGI_FORMAT& format) {
			const UINT slice = T.dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 0u : r.arraySlice;
			subresource = CalcSubresourceFor(T, r.mip, slice);
			format = T.fmt;
			const D3D12_RESOURCE_DESC desc = T.res->GetDesc();
			bool depth = false;
			switch (desc.Format) {
			case DXGI_FORMAT_D16_UNORM:
			case DXGI_FORMAT_D24_UNORM_S8_UINT:
			case DXGI_FORMAT_D32_FLOAT:
			case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
			case DXGI_FORMAT_R24G8_TYPELESS:
			case DXGI_FORMAT_R32G8X24_TYPELESS:
				depth = true;
				break;
			default:
				break;
			}
			if (!depth) {
				return;
			}
			const UINT planes = D3D12GetFormatPlaneCount(impl.pNativeDevice.Get(), desc.Format);
			const UINT plane = (std::min)(r.plane, planes ? planes - 1 : 0u);
			subresource = D3D12CalcSubresource(r.mip, slice, plane, T.tex.mips, T.tex.arraySize);
			D3D12_PLACED_SUBRESOURCE_FOOTPRINT placed{};
			impl.pNativeDevice->GetCopyableFootprints(&desc, subresource, 1, 0, &placed, nullptr, nullptr, nullptr);
			if (placed.Footprint.Format != DXGI_FORMAT_UNKNOWN) {
				format = placed.Footprint.Format;
			}
		}

		// Bundles cannot hold barriers, clears, copies, queries, render-target, viewport or scissor changes: such a command is
		// not recorded and the bundle fails (End reports it).
		static bool DxRejectInBundle(CommandList* cl, const char* command) noexcept {
			auto* l = dx12_detail::CL(cl);
			if (!l || !l->bundle) {
				return false;
			}
			spdlog::error("D3D12: {} was recorded into a bundle (a secondary list)", command);
			if (l->pendingError == Result::Ok) {
				l->pendingError = Result::InvalidCall;
			}
			BreakIfDebugging();
			return true;
		}

		// ---- Close diagnostics and debug labels ----
		// D3D12 reports an invalid command only at Close (E_INVALIDARG), with no word of which one unless the debug layer is on. Each
		// list keeps its last commands in a small ring and the debug labels open around them, and a failed Close logs both.

		/** @brief Notes a recorded command in the list's ring. kind is a literal that names the command and what a, b and c hold. */
		static void Dx12NoteCommand(Dx12CommandList* l, const char* kind, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0) noexcept {
			if (!l)
				return;
			auto& entry = l->recorded[l->recordedCount % Dx12CommandList::kRecordedCommands];
			entry.kind = kind;
			entry.label = l->openLabels.empty() ? UINT32_MAX : l->openLabels.back();
			entry.a = a;
			entry.b = b;
			entry.c = c;
			++l->recordedCount;
		}

		/** @brief The name of the label at index a_label, or a stand-in. */
		static const char* Dx12LabelName(const Dx12CommandList& l, uint32_t a_label) noexcept {
			if (a_label == UINT32_MAX)
				return "(no label)";
			return a_label < l.labels.size() ? l.labels[a_label] : "(label past the cap)";
		}

		/** @brief The innermost open debug label of the list (the graph's pass), or a stand-in. */
		static const char* Dx12OpenLabel(const Dx12CommandList& l) noexcept {
			return Dx12LabelName(l, l.openLabels.empty() ? UINT32_MAX : l.openLabels.back());
		}

		/** @brief BASICRHI_KEPT_LIST_CHECK: notes a resource the recording names, as its handle resolves now. */
		static void Dx12KeptBake(Dx12CommandList* l, ResourceHandle a_handle, const Dx12Resource* a_resource, const char* a_use) noexcept {
			Dx12TapTouch(l, a_handle, a_resource);
			if (!l || !a_resource || !a_resource->res || !Dx12KeptNotes())
				return;
			ID3D12Resource* res = a_resource->res.Get();
			// Only the last few are compared for repeats, so a list of many barriers costs little to note.
			const size_t count = l->keptResources.size();
			for (size_t i = count > 8 ? count - 8 : 0; i < count; ++i) {
				const auto& kept = l->keptResources[i];
				if (kept.handle.index == a_handle.index && kept.handle.generation == a_handle.generation && kept.res == res)
					return;
			}
			if (count >= 512)
				return;
			try {
				l->keptResources.push_back({ a_handle, res, a_resource->placedHeap, a_resource->placedOffset, a_resource->placedSize, a_use,
					l->openLabels.empty() ? UINT32_MAX : l->openLabels.back() });
			} catch (...) {
			}
		}

		/** @brief BASICRHI_KEPT_LIST_CHECK: notes a descriptor slot the recording reads or copied, with what it describes now. */
		static void Dx12KeptBakeSlot(Dx12CommandList* l, SIZE_T a_cpu, uint32_t a_index, const char* a_use) noexcept {
			if (!l || !a_cpu || l->keptSlots.size() >= 256 || !Dx12KeptNotes())
				return;
			// Root constants are noted for the list's first 256 values only: a list of many draws pushes many indices. A value that names
			// no written slot is dropped by the report.
			if (std::strcmp(a_use, "root constant") == 0 && ++l->keptRootLookups > 256)
				return;
			for (const auto& kept : l->keptSlots)
				if (kept.cpu == a_cpu)
					return;
			try {
				l->keptSlots.push_back({ a_cpu, nullptr, a_index, a_use, l->openLabels.empty() ? UINT32_MAX : l->openLabels.back() });
			} catch (...) {
			}
		}

		/** @brief A D3D12 object's debug name (SetName), or "(unnamed)". */
		static std::string Dx12ObjectName(ID3D12Object* a_object) noexcept {
			wchar_t name[128]{};
			UINT size = sizeof(name) - sizeof(wchar_t);
			if (!a_object || FAILED(a_object->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, name)) || size == 0)
				return "(unnamed)";
			try {
				return Dx12WideToUtf8(name);
			} catch (...) {
				return "(unnamed)";
			}
		}

		/** @brief Forgets the commands and labels of the last recording: the list starts recording again. */
		static void Dx12ResetDiagnostics(Dx12CommandList& l) noexcept {
			Dx12TapReset(l);
			static std::atomic<uint64_t> recordings{ 0 };
			l.recording = recordings.fetch_add(1, std::memory_order_relaxed) + 1;
			l.executed = false;
			l.ranBehind = 0;
			l.recordedCount = 0;
			l.labels.clear();
			l.openLabels.clear();
			l.indirects.clear();
			l.keptResources.clear();
			l.keptSlots.clear();
			l.keptCloseSeq = 0;
			l.keptCheckedSeq = 0;
			l.keptRootLookups = 0;
			l.submitsSinceReset = 0;
			l.recordThread = GetCurrentThreadId();
			l.csuHeapCpuStart = {};
			l.csuHeapCapacity = 0;
		}

		/**
		 * @brief An invalid command BasicRHI does not record, because D3D12 would fail the whole list at Close for it: true for the first
		 * 16 reports of a call site, which the caller logs with Dx12OpenLabel (the pass) and the list's name.
		 */
		static bool Dx12ReportSkipped(std::atomic<uint32_t>& a_reports) noexcept {
			return a_reports.fetch_add(1, std::memory_order_relaxed) < 16;
		}

		/** @brief After a failed Close: the list's last commands, oldest first, each with the label open around it. */
		static void Dx12LogRecordedCommands(const Dx12CommandList& l) noexcept {
			const uint32_t count = (std::min)(l.recordedCount, Dx12CommandList::kRecordedCommands);
			spdlog::error("D3D12 command-list Close failed: '{}' recorded {} commands since its reset; the last {} follow, oldest first ({} labels open at Close)",
				l.debugName, l.recordedCount, count, l.openLabels.size());
			for (uint32_t i = l.recordedCount - count; i < l.recordedCount; ++i) {
				const auto& entry = l.recorded[i % Dx12CommandList::kRecordedCommands];
				spdlog::error("D3D12   #{} {} a={} b={} c={} in '{}'", i, entry.kind ? entry.kind : "?", entry.a, entry.b, entry.c, Dx12LabelName(l, entry.label));
			}
		}

		/**
		 * @brief A debug label as PIX, RenderDoc and Nsight read it on D3D12: BeginEvent with metadata 0 (WINPIX_EVENT_UNICODE_VERSION) and
		 * the name as a null-terminated UTF-16 string, as pix3's PIXBeginEvent falls back to. The colour is not carried.
		 */
		static void Dx12LabelEvent(ID3D12GraphicsCommandList* a_list, const char* a_name, bool a_marker) noexcept {
			wchar_t text[256]{};
			const char* name = a_name ? a_name : "";
			int written = MultiByteToWideChar(CP_UTF8, 0, name, -1, text, static_cast<int>(std::size(text)));
			if (written <= 0) {
				// Longer than the buffer (or invalid UTF-8): the part that fits.
				text[std::size(text) - 1] = L'\0';
				written = static_cast<int>(wcslen(text)) + 1;
			}
			const UINT bytes = static_cast<UINT>(written) * sizeof(wchar_t);
			if (a_marker)
				a_list->SetMarker(0, text, bytes);
			else
				a_list->BeginEvent(0, text, bytes);
		}

		static void cl_beginDebugLabel(CommandList* cl, const float /*rgba*/[4], const char* name) noexcept {
			auto* l = dx12_detail::CL(cl);
			if (!l || !l->cl)
				return;
			Dx12LabelEvent(l->cl.Get(), name, false);
			if (auto* dev = dx12_detail::Dev(cl); dev && dev->amdMarkers)
				dev->amdMarkers->PushMarker(l->cl.Get(), name ? name : "");
			Dx12WriteCrashMarker(*l, name ? name : "");
			uint32_t index = UINT32_MAX;
			if (l->labels.size() < Dx12CommandList::kMaxLabels) {
				try {
					l->labels.push_back(name ? name : "");
					index = static_cast<uint32_t>(l->labels.size() - 1);
				} catch (...) {
				}
			}
			try {
				l->openLabels.push_back(index);
			} catch (...) {
			}
		}

		static void cl_endDebugLabel(CommandList* cl) noexcept {
			auto* l = dx12_detail::CL(cl);
			if (!l || !l->cl)
				return;
			l->cl->EndEvent();
			if (auto* dev = dx12_detail::Dev(cl); dev && dev->amdMarkers)
				dev->amdMarkers->PopMarker(l->cl.Get());
			if (!l->openLabels.empty()) {
				const uint32_t open = l->openLabels.back();
				if (l->dev && l->dev->crashMarkers.enabled)
					Dx12WriteCrashMarker(*l, std::string("end: ") + (open < l->labels.size() ? l->labels[open] : std::string()));
				l->openLabels.pop_back();
			}
		}

		static void cl_insertDebugLabel(CommandList* cl, const float /*rgba*/[4], const char* name) noexcept {
			auto* l = dx12_detail::CL(cl);
			if (!l || !l->cl)
				return;
			Dx12LabelEvent(l->cl.Get(), name, true);
			if (auto* dev = dx12_detail::Dev(cl); dev && dev->amdMarkers)
				dev->amdMarkers->SetMarker(l->cl.Get(), name ? name : "");
		}

		static Result cl_endChecked(CommandList* cl) noexcept {
			ZoneScopedN("RHI.DX12.EndList");
			auto* w = dx12_detail::CL(cl);
			if (!w || !w->cl) return Result::InvalidArgument;
			while (w && !w->tracyGpuZoneStack.empty()) {
#if BASICRHI_ENABLE_TRACY_GPU_PROFILING
				const auto openZone = w->tracyGpuZoneStack.back();
				auto* context = static_cast<tracy::D3D12QueueCtx*>(openZone.context);
				if (context) {
					const uint32_t beginQueryId = openZone.beginQueryId;
					const uint32_t endQueryId = beginQueryId + 1;
					w->cl->EndQuery(context->m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, endQueryId);
					w->cl->ResolveQueryData(
						context->m_queryHeap,
						D3D12_QUERY_TYPE_TIMESTAMP,
						beginQueryId,
						2,
						context->m_readbackBuffer,
						beginQueryId * sizeof(uint64_t));
					w->tracyGpuZoneEvents.push_back({ context, endQueryId, false, {} });
				}
#endif
				w->tracyGpuZoneStack.pop_back();
			}
			Dx12WriteCrashMarker(*w, "command list end", true);
			const auto closeResult = w->cl->Close();
			w->open = false;
			w->closeFailed = FAILED(closeResult);
			if (Dx12KeptListCheckMode() > 0) {
				w->keptCloseSeq = Dx12KeptCheck().seq.load(std::memory_order_acquire);
				w->keptCheckedSeq = w->keptCloseSeq;
			}
			if (FAILED(closeResult) && w->dev && w->dev->pNativeDevice) {
				const auto messageCount = Dx12GetInfoQueueMessageCount(w->dev->pNativeDevice.Get());
				Dx12LogInfoQueueMessagesSince(w->dev->pNativeDevice.Get(),
					messageCount > 64 ? messageCount - 64 : 0, 64);
				spdlog::error("D3D12 command-list Close failed: hr=0x{:08x} type={} name='{}'",
					static_cast<uint32_t>(closeResult), static_cast<uint32_t>(w->type), w->debugName);
				Dx12LogRecordedCommands(*w);
				spdlog::default_logger()->flush();
			}
			if (SUCCEEDED(closeResult) && w->pendingError != Result::Ok) {
				return w->pendingError;
			}
			return ToRHI(closeResult);
		}
		static void cl_end(CommandList* cl) noexcept { (void)cl_endChecked(cl); }
		/** @brief BASICRHI_D3D12_RESET_TRACE=1: each list keeps the stack of its last reset, logged with a reset of it while it records. */
		static bool Dx12ResetTrace() noexcept {
			static const bool enabled = [] {
				char* value = nullptr;
				size_t length = 0;
				const bool on = _dupenv_s(&value, &length, "BASICRHI_D3D12_RESET_TRACE") == 0 && value && std::strcmp(value, "1") == 0;
				std::free(value);
				return on;
			}();
			return enabled;
		}

		/** @brief "module+0xoffset" for a code address. */
		static std::string Dx12DescribeAddress(void* a_address) noexcept {
			HMODULE module = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_address), &module) || !module)
				return std::format("{}", a_address);
			char path[MAX_PATH]{};
			GetModuleFileNameA(module, path, MAX_PATH);
			const char* name = std::strrchr(path, '\\');
			return std::format("{}+{:#x}", name ? name + 1 : path, reinterpret_cast<uintptr_t>(a_address) - reinterpret_cast<uintptr_t>(module));
		}

		/** @brief Records the caller's stack as the list's last reset (BASICRHI_D3D12_RESET_TRACE=1). */
		static void Dx12NoteReset(Dx12CommandList& a_list) noexcept {
			if (Dx12ResetTrace())
				a_list.resetDepth = CaptureStackBackTrace(2, static_cast<DWORD>(a_list.resetStack.size()), a_list.resetStack.data(), nullptr);
		}

		/** @brief Closes a list that is still recording, so it or its allocator can be reset (its commands are dropped). Logged once. */
		static void Dx12CloseRecording(Dx12CommandList& a_list) noexcept {
			if (!a_list.open || !a_list.cl)
				return;
			a_list.cl->Close();
			a_list.open = false;
			static std::atomic_flag logged;
			if (!logged.test_and_set()) {
				spdlog::warn("D3D12: '{}' was reset while it recorded; it was closed first and its commands dropped (logged once{})", a_list.debugName,
					Dx12ResetTrace() ? "; its previous reset's stack follows" : "; BASICRHI_D3D12_RESET_TRACE=1 logs the stack of the reset that began it");
				for (uint16_t i = 0; i < a_list.resetDepth; ++i)
					spdlog::warn("D3D12:   #{} {}", i, Dx12DescribeAddress(a_list.resetStack[i]));
			}
		}

		/** @brief Lists the list in the allocator it is reset onto, and takes it out of the previous one's lists. The caller holds
		 * both allocators (CommandList::Recycle). */
		static void Dx12MoveToAllocator(Dx12CommandList& a_list, CommandListHandle a_handle, const CommandAllocator& a_allocator) noexcept {
			const CommandAllocatorHandle to = a_allocator.GetHandle();
			if (a_list.recordedFrom.index == to.index && a_list.recordedFrom.generation == to.generation)
				return;
			const auto same = [&](const CommandListHandle& h) { return h.index == a_handle.index && h.generation == a_handle.generation; };
			if (a_list.dev) {
				if (auto* from = a_list.dev->allocators.get(a_list.recordedFrom))
					std::erase_if(from->lists, same);
			}
			auto* allocator = const_cast<Dx12Allocator*>(dx12_detail::Alloc(&a_allocator));
			if (std::find_if(allocator->lists.begin(), allocator->lists.end(), same) == allocator->lists.end())
				allocator->lists.push_back(a_handle);
			a_list.recordedFrom = to;
		}

		static void cl_reset(CommandList* cl, const CommandAllocator& ca) noexcept {
			ZoneScopedN("RHI.DX12.ResetList");
			auto* l = dx12_detail::CL(cl);
			auto* a = dx12_detail::Alloc(&ca);
#if BUILD_TYPE == BUILD_DEBUG
			if (!l) {
				BreakIfDebugging();
				spdlog::error("cl_reset: invalid command list");
			}
			if (!a) {
				BreakIfDebugging();
				spdlog::error("cl_reset: invalid command allocator");
			}
			l->boundPipeline = nullptr;
#endif
			Dx12DropPieces(*l);
			l->boundLayout = {};
			l->boundLayoutPtr = nullptr;
			l->rootConstantValues.clear();
			l->csuHeapGpuStart = {};
			l->csuHeapIncrement = 0;
			l->activeRootCbvShadowStateCount = 0;
			l->stencilRef = 0;
			l->stencilRefApplied = false;
			l->topology = PrimitiveTopology::Unknown;
			std::fill(std::begin(l->blendFactor), std::end(l->blendFactor), 1.0f);
			l->blendFactorApplied = false;
			for (auto& page : l->rootCbvScratchPages) {
				page.cursor = 0;
			}
			l->tracyGpuZoneStack.clear();
			l->tracyGpuZoneEvents.clear();
			l->tracyGpuZoneEventsSubmitted = false;
			l->pendingError = Result::Ok;
			Dx12ResetDiagnostics(*l);
			ID3D12CommandAllocator* resetAllocator = l->bundle ? a->bundleAlloc.Get() : a->alloc.Get();
			if (!resetAllocator) {
				spdlog::error("D3D12 command list Reset for '{}': the allocator has no bundle allocator (not the one the secondary was made from)", l->debugName);
				l->pendingError = Result::InvalidArgument;
				BreakIfDebugging();
				return;
			}
			// The RHI lets a list be reset while it records (Vulkan resets a recording command buffer). D3D12 resets only a closed
			// list, so a list still recording is closed first and its commands are dropped.
			Dx12CloseRecording(*l);
			// D3D12 lets a list be reset while its last submission runs (only its allocator must wait), so this is logged, never fatal.
			if (uint64_t completed = 0; Dx12ListLifetimeMode() > 0 && Dx12ListPending(*l, completed))
				Dx12ListLifetimeViolation("list reset while its last submission is pending (legal on D3D12 by itself)", *l, completed, -1, false);
			// A secondary (a bundle) does not record after Recycle, as on Vulkan: D3D12's Reset would open it, so the Reset waits for
			// BeginSecondary, which makes it record. Recycle -> not recording, BeginSecondary -> recording, End -> closed.
			if (l->bundle) {
				l->pendingReset = resetAllocator;
				l->closeFailed = false;
				Dx12MoveToAllocator(*l, cl->GetHandle(), ca);
				return;
			}
			const HRESULT resetResult = l->cl->Reset(resetAllocator, nullptr);
			if (FAILED(resetResult)) {
				spdlog::error(
					"D3D12 command list Reset failed for '{}': HRESULT 0x{:08X}",
					l->debugName,
					static_cast<unsigned>(resetResult));
				BreakIfDebugging();
			} else {
				l->open = true;
				l->closeFailed = false;
				Dx12NoteReset(*l);
				Dx12BeginCrashMarkerRecording(*l);
				Dx12WriteCrashMarker(*l, "command list begin");
				// Reset onto another allocator: that allocator's Reset closes it now, the old one's no more.
				Dx12MoveToAllocator(*l, cl->GetHandle(), ca);
			}
		}

		static Result cl_beginTracyGpuZone(CommandList* commandList, const Queue& queue, const char* name) noexcept {
#if BASICRHI_ENABLE_TRACY_GPU_PROFILING
			auto* listState = dx12_detail::CL(commandList);
			auto* queueState = dx12_detail::QState(&queue);
			if (!listState || !listState->cl || !queueState || !queueState->tracyGpuContext || !name) {
				return Result::InvalidArgument;
			}
			if (listState->dev != queueState->dev || listState->type != queueState->pNativeQueue->GetDesc().Type || listState->bundle) {
				return Result::InvalidArgument;
			}
#ifdef TRACY_ON_DEMAND
			if (!tracy::GetProfiler().IsConnected()) {
				try {
					listState->tracyGpuZoneStack.reserve(listState->tracyGpuZoneStack.size() + 1);
					listState->tracyGpuZoneStack.push_back({});
				}
				catch (...) {
					return Result::OutOfMemory;
				}
				return Result::Ok;
			}
#endif
			std::string zoneName;
			try {
				zoneName = name;
				listState->tracyGpuZoneEvents.reserve(listState->tracyGpuZoneEvents.size() + 2);
				listState->tracyGpuZoneStack.reserve(listState->tracyGpuZoneStack.size() + 1);
			}
			catch (...) {
				return Result::OutOfMemory;
			}
			auto* context = static_cast<tracy::D3D12QueueCtx*>(queueState->tracyGpuContext);
			if (!listState->tracyGpuZoneEvents.empty() &&
				listState->tracyGpuZoneEvents.front().context != context) {
				return Result::InvalidArgument;
			}
			const uint32_t queryId = context->NextQueryId();
			listState->cl->EndQuery(context->m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, queryId);
			listState->tracyGpuZoneEvents.push_back({ context, queryId, true, std::move(zoneName) });
			listState->tracyGpuZoneStack.push_back({ context, queryId });
			return Result::Ok;
#else
			(void)commandList;
			(void)queue;
			(void)name;
			return Result::Unsupported;
#endif
		}

		static void cl_endTracyGpuZone(CommandList* commandList) noexcept {
			auto* listState = dx12_detail::CL(commandList);
			if (!listState || listState->tracyGpuZoneStack.empty()) {
				return;
			}
#if BASICRHI_ENABLE_TRACY_GPU_PROFILING
			const auto openZone = listState->tracyGpuZoneStack.back();
			auto* context = static_cast<tracy::D3D12QueueCtx*>(openZone.context);
			if (context) {
				const uint32_t beginQueryId = openZone.beginQueryId;
				const uint32_t endQueryId = beginQueryId + 1;
				listState->cl->EndQuery(context->m_queryHeap, D3D12_QUERY_TYPE_TIMESTAMP, endQueryId);
				listState->cl->ResolveQueryData(
					context->m_queryHeap,
					D3D12_QUERY_TYPE_TIMESTAMP,
					beginQueryId,
					2,
					context->m_readbackBuffer,
					beginQueryId * sizeof(uint64_t));
				listState->tracyGpuZoneEvents.push_back({ context, endQueryId, false, {} });
			}
#endif
			listState->tracyGpuZoneStack.pop_back();
		}

		static bool DxSafeClearRenderTargetView(
			ID3D12GraphicsCommandList* commandList,
			D3D12_CPU_DESCRIPTOR_HANDLE cpu,
			const float* rgba) noexcept {
			__try {
				commandList->ClearRenderTargetView(cpu, rgba, 0, nullptr);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		static bool DxSafeOMSetRenderTargets(
			ID3D12GraphicsCommandList* commandList,
			UINT numRtvs,
			const D3D12_CPU_DESCRIPTOR_HANDLE* rtvs,
			const D3D12_CPU_DESCRIPTOR_HANDLE* dsv) noexcept {
			__try {
				commandList->OMSetRenderTargets(numRtvs, rtvs, FALSE, dsv);
				return true;
			}
			__except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		static void cl_beginPass(CommandList* cl, const PassBeginInfo& p) noexcept {
			ZoneScopedN("RHI.DX12.BeginPass");
			if (DxRejectInBundle(cl, "BeginPass")) {
				return;
			}
			auto* l = dx12_detail::CL(cl);
			if (!l) {
				BreakIfDebugging();
				return;
			}
			Dx12NoteCommand(l, "BeginPass(colours, -, -)", p.colors.size);

			// At most eight render targets: kept on the stack, so a pass begin allocates nothing.
			std::array<D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT> rtvs{};
			uint32_t rtvCount = 0;
			for (uint32_t i = 0; i < p.colors.size && i < rtvs.size(); ++i) {
				D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
				if (DxGetDstCpu(l->dev, p.colors.data[i].rtv, cpu, D3D12_DESCRIPTOR_HEAP_TYPE_RTV)) {
					rtvs[rtvCount++] = cpu;
					Dx12KeptBakeSlot(l, cpu.ptr, p.colors.data[i].rtv.index, "render target (copied at record)");
					if (p.colors.data[i].resource.valid()) {
						const auto* target = l->dev->resources.get(p.colors.data[i].resource);
						Dx12KeptBake(l, p.colors.data[i].resource, target, "render target");
						Dx12TapTarget(l, p.colors.data[i].resource, target, false, p.colors.data[i].loadOp != LoadOp::Load);
					}
					if (p.colors.data[i].loadOp == LoadOp::Clear) {
						if (!DxSafeClearRenderTargetView(l->cl.Get(), cpu, p.colors.data[i].clear.rgba)) {
							spdlog::critical(
								"DX12 BeginPass: ClearRenderTargetView crashed for color[{}] cpu=0x{:X}",
								i,
								static_cast<unsigned long long>(cpu.ptr));
							LogDredData();
							BreakIfDebugging();
							std::abort();
						}
					}
					else if (p.colors.data[i].loadOp == LoadOp::DontCare) {
						// Placed RT/DS resources in shared heaps must be initialized by a
						// clear, copy, or discard before their first draw. The graph records
						// the attachment transition in this same command list, so discard the
						// view's mip and slices after that transition and before binding the attachment.
						if (auto* resource = l->dev->resources.get(p.colors.data[i].resource);
							resource && resource->res) {
							if (p.colors.data[i].mipSlice >= 0) {
								const D3D12_RESOURCE_DESC desc = resource->res->GetDesc();
								const UINT layers = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1u : desc.DepthOrArraySize;
								const DescriptorSlot rtv = p.colors.data[i].rtv;
								Dx12RtvSlices slices{};
								if (const auto* heap = l->dev->descHeaps.get(rtv.heap); heap && heap->rtvSlices && rtv.index < heap->rtvSlices->size())
									slices = (*heap->rtvSlices)[rtv.index];
								for (UINT slice = slices.first; slice < layers && slice - slices.first < slices.count; ++slice) {
									D3D12_DISCARD_REGION region{};
									region.FirstSubresource = static_cast<UINT>(p.colors.data[i].mipSlice) + slice * desc.MipLevels;
									region.NumSubresources = 1;
									l->cl->DiscardResource(resource->res.Get(), &region);
								}
							}
							else {
								l->cl->DiscardResource(resource->res.Get(), nullptr);
							}
						}
					}
				}
				else {
					spdlog::error(
						"DX12 BeginPass: failed to resolve RTV descriptor for color[{}] heap=({}, {}) index={}",
						i,
						p.colors.data[i].rtv.heap.index,
						p.colors.data[i].rtv.heap.generation,
						p.colors.data[i].rtv.index);
				}
			}

			D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
			const D3D12_CPU_DESCRIPTOR_HANDLE* pDsv = nullptr;
			if (p.depth) {
				if (DxGetDstCpu(l->dev, p.depth->dsv, dsv, D3D12_DESCRIPTOR_HEAP_TYPE_DSV)) {
					pDsv = &dsv;
					Dx12KeptBakeSlot(l, dsv.ptr, p.depth->dsv.index, "depth stencil (copied at record)");
					if (p.depth->resource.valid()) {
						const auto* target = l->dev->resources.get(p.depth->resource);
						Dx12KeptBake(l, p.depth->resource, target, "depth stencil");
						Dx12TapTarget(l, p.depth->resource, target, true, p.depth->depthLoad != LoadOp::Load);
					}
					if (p.depth->depthLoad == LoadOp::Clear || p.depth->stencilLoad == LoadOp::Clear) {
						const auto& c = p.depth->clear;
						l->cl->ClearDepthStencilView(
							dsv,
							(p.depth->depthLoad == LoadOp::Clear ? D3D12_CLEAR_FLAG_DEPTH : (D3D12_CLEAR_FLAGS)0) |
							(p.depth->stencilLoad == LoadOp::Clear ? D3D12_CLEAR_FLAG_STENCIL : (D3D12_CLEAR_FLAGS)0),
							c.depthStencil.depth, c.depthStencil.stencil, 0, nullptr);
					}
					else if (p.depth->depthLoad == LoadOp::DontCare || p.depth->stencilLoad == LoadOp::DontCare) {
						// See the color-attachment DontCare handling above.  A depth/stencil
						// write does not need an explicit DiscardResource call either.
					}
				}
			}

			if (!DxSafeOMSetRenderTargets(l->cl.Get(), (UINT)rtvCount, rtvs.data(), pDsv)) {
				spdlog::critical("DX12 BeginPass: OMSetRenderTargets crashed");
				// Name each attachment, so a stale view can be traced to its resource.
				for (uint32_t i = 0; i < p.colors.size; ++i) {
					const auto handle = p.colors.data[i].resource;
					auto* resource = l->dev->resources.get(handle);
					wchar_t wide[128]{};
					UINT bytes = sizeof(wide) - sizeof(wchar_t);
					if (resource && resource->res)
						(void)resource->res->GetPrivateData(WKPDID_D3DDebugObjectNameW, &bytes, wide);
					std::string name;
					for (const wchar_t* c = wide; *c; ++c)
						name.push_back(*c < 128 ? static_cast<char>(*c) : '?');
					spdlog::critical("DX12 BeginPass: color[{}] resource ({}, {}) {} rtv heap=({}, {}) index={} name '{}'", i, handle.index, handle.generation,
						resource ? (resource->res ? "live" : "without a resource") : "gone", p.colors.data[i].rtv.heap.index, p.colors.data[i].rtv.heap.generation,
						p.colors.data[i].rtv.index, name);
				}
				LogDredData();
				BreakIfDebugging();
				std::abort();
			}
			D3D12_VIEWPORT vp{ (float)p.x,(float)p.y,(float)p.width,(float)p.height,p.minDepth,p.maxDepth };
			D3D12_RECT sc{ (LONG)p.x,(LONG)p.y,(LONG)(p.x + p.width),(LONG)(p.y + p.height) };
			l->cl->RSSetViewports(1, &vp);
			l->cl->RSSetScissorRects(1, &sc);
		}

		static void cl_endPass(CommandList* /*cl*/) noexcept {} // nothing to do in DX12

		// Sets the bound layout's PushIndex tables from the pushed slots: every table, or only those whose slot is in dwords
		// [a_first, a_first + a_count) of root parameter a_pushRootIndex. A table is set once its slot was pushed and a
		// shader-visible CBV/SRV/UAV heap is set, on the bind points the slot was pushed for.
		static void Dx12SetPushIndexTables(Dx12CommandList* l, uint32_t a_pushRootIndex = UINT32_MAX, uint32_t a_first = 0, uint32_t a_count = UINT32_MAX) noexcept {
			const Dx12PipelineLayout* L = l->boundLayoutPtr;
			if (!L || L->pushIndexTables.empty() || l->csuHeapGpuStart.ptr == 0) {
				return;
			}
			for (const auto& table : L->pushIndexTables) {
				if (a_pushRootIndex != UINT32_MAX &&
					(table.pushRootIndex != a_pushRootIndex || table.dword < a_first || table.dword - a_first >= a_count)) {
					continue;
				}
				const auto entry = std::find_if(l->rootConstantValues.begin(), l->rootConstantValues.end(),
					[&](const auto& values) { return values.rootIndex == table.pushRootIndex; });
				if (entry == l->rootConstantValues.end() || table.dword >= entry->values.size() || (entry->written & (1ull << table.dword)) == 0) {
					continue;
				}
				const uint64_t slot = static_cast<uint64_t>(entry->values[table.dword]) + table.slotOffset;
				const D3D12_GPU_DESCRIPTOR_HANDLE handle{ l->csuHeapGpuStart.ptr + slot * l->csuHeapIncrement };
				if (l->csuHeapCpuStart.ptr && !table.shaderResources)
					Dx12KeptBakeSlot(l, l->csuHeapCpuStart.ptr + SIZE_T(slot) * l->csuHeapIncrement, static_cast<uint32_t>(slot), "push-index table");
				Dx12TapSlot(l, static_cast<uint32_t>(slot));
				if (entry->graphics) {
					l->cl->SetGraphicsRootDescriptorTable(table.rootIndex, handle);
				}
				if (entry->compute) {
					l->cl->SetComputeRootDescriptorTable(table.rootIndex, handle);
				}
			}
		}

		// Sets the bound layout's PushAddress buffers from the pushed addresses: every one, or only those with a dword in
		// [a_first, a_first + a_count) of root parameter a_pushRootIndex. One is set once both its dwords were pushed and are not zero.
		static void Dx12SetPushAddressBuffers(Dx12CommandList* l, uint32_t a_pushRootIndex = UINT32_MAX, uint32_t a_first = 0, uint32_t a_count = UINT32_MAX) noexcept {
			const Dx12PipelineLayout* L = l->boundLayoutPtr;
			if (!L) {
				return;
			}
			for (const auto& buffer : L->pushAddressBuffers) {
				if (a_pushRootIndex != UINT32_MAX && (buffer.pushRootIndex != a_pushRootIndex || buffer.dword + 1 < a_first ||
														 (buffer.dword >= a_first && buffer.dword - a_first >= a_count))) {
					continue;
				}
				const auto entry = std::find_if(l->rootConstantValues.begin(), l->rootConstantValues.end(),
					[&](const auto& values) { return values.rootIndex == buffer.pushRootIndex; });
				if (entry == l->rootConstantValues.end() || buffer.dword + 1 >= entry->values.size() || ((entry->written >> buffer.dword) & 3ull) != 3ull) {
					continue;
				}
				const D3D12_GPU_VIRTUAL_ADDRESS address = uint64_t(entry->values[buffer.dword]) | (uint64_t(entry->values[buffer.dword + 1]) << 32);
				if (!address) {
					continue;
				}
				if (entry->graphics) {
					l->cl->SetGraphicsRootConstantBufferView(buffer.rootIndex, address);
				}
				if (entry->compute) {
					l->cl->SetComputeRootConstantBufferView(buffer.rootIndex, address);
				}
			}
		}

		static void cl_bindLayout(CommandList* cl, PipelineLayoutHandle layoutH) noexcept {
			auto* impl = dx12_detail::CL(cl);
			auto* dev = impl->dev;
			auto* L = dev->pipelineLayouts.get(layoutH);
			if (!L || !L->root) {
				BreakIfDebugging();
				return;
			}

			switch (impl->type) {
			case D3D12_COMMAND_LIST_TYPE_DIRECT:
			case D3D12_COMMAND_LIST_TYPE_BUNDLE:  // a secondary binds its own, as on Vulkan
				impl->cl->SetGraphicsRootSignature(L->root.Get());
				impl->cl->SetComputeRootSignature(L->root.Get());
				break;
			case D3D12_COMMAND_LIST_TYPE_COMPUTE:
				impl->cl->SetComputeRootSignature(L->root.Get());
				break;
			case D3D12_COMMAND_LIST_TYPE_COPY:
				// no root signature for copy-only lists
				BreakIfDebugging();
				break;
			}

			if (impl->boundLayout.index != layoutH.index || impl->boundLayout.generation != layoutH.generation) {
				impl->activeRootCbvShadowStateCount = 0;
				impl->rootConstantValues.clear();
			}
			impl->boundLayout = layoutH;
			impl->boundLayoutPtr = L;
			// Rebinding the same layout keeps the pushed values: set its tables and constant buffers again.
			Dx12SetPushIndexTables(impl);
			Dx12SetPushAddressBuffers(impl);
		}
		static void cl_bindPipeline(CommandList* cl, PipelineHandle psoH) noexcept {
			ZoneScopedN("RHI.DX12.BindPipeline");
			auto* l = dx12_detail::CL(cl);
			auto* dev = l->dev;
			if (auto* P = dev->pipelines.get(psoH)) {
				if (!P->isRayTracing && !P->pso) {
					spdlog::error("cl_bindPipeline: pipeline handle {} generation {} has no pipeline state",
						psoH.index, psoH.generation);
					BreakIfDebugging();
					return;
				}
#if BUILD_MODE == BUILD_DEBUG
				l->boundPipeline = P;
#endif
				if (P->isRayTracing) {
					if (!P->stateObject || P->isRayTracingLibrary) {
						BreakIfDebugging();
						return;
					}
					l->cl->SetPipelineState1(P->stateObject.Get());
					return;
				}
				l->cl->SetPipelineState(P->pso.Get());
				// Points, lines and triangles do not mix: the pipeline's own topology replaces one of another kind.
				if (P->topology != PrimitiveTopology::Unknown && !SameTopologyKind(P->topology, l->topology)) {
					l->cl->IASetPrimitiveTopology(ToDX(P->topology));
					l->topology = P->topology;
				}
				if (P->readsStencilRef && !l->stencilRefApplied) {
					l->cl->OMSetStencilRef(l->stencilRef);
					l->stencilRefApplied = true;
				}
				if (P->readsBlendFactor && !l->blendFactorApplied) {
					l->cl->OMSetBlendFactor(l->blendFactor);
					l->blendFactorApplied = true;
				}
				#if BASICRHI_ENABLE_RESHAPE
				if (dev->debugInstrumentation.state.active && P->pso) {
					::PipelineState* pipelineState = nullptr;
					if (SUCCEEDED(P->pso->QueryInterface(__uuidof(::PipelineState), reinterpret_cast<void**>(&pipelineState)))
						&& pipelineState
						&& pipelineState->uid != kInvalidPipelineUID) {
						std::lock_guard guard(dev->debugInstrumentation.mutex);
						Dx12ObserveBoundPipelineShadersUnlocked(dev->debugInstrumentation, pipelineState);
						Dx12ObservePipelineUsageUnlocked(
							dev->debugInstrumentation,
							pipelineState->uid,
							Dx12MapReShapePipelineKind(static_cast<uint32_t>(pipelineState->type)),
							pipelineState->debugName,
							l->instrumentationPassName.c_str(),
							l->instrumentationTechniquePath.c_str());
						dev->debugInstrumentation.pendingPipelineStatusRequests.insert(pipelineState->uid);
						if (pipelineState->debugName && *pipelineState->debugName) {
							dev->debugInstrumentation.pipelineNames[pipelineState->uid] = pipelineState->debugName;
						} else if (dev->debugInstrumentation.pipelineNames.find(pipelineState->uid) == dev->debugInstrumentation.pipelineNames.end()) {
							dev->debugInstrumentation.pendingPipelineNameRequests.insert(pipelineState->uid);
						}
					}
				}
				#endif
				return;
			}
			// Invalid captured handles are a correctness failure in every build.  The
			// old BUILD_TYPE guard was also inconsistent with this file's BUILD_MODE
			// configuration, which made queued-pipeline lifetime failures silent in
			// RelWithDebInfo.
			spdlog::error("cl_bindPipeline: invalid pipeline handle {} generation {}",
				psoH.index, psoH.generation);
			#if BUILD_MODE == BUILD_DEBUG
			l->boundPipeline = nullptr;
			BreakIfDebugging();
			#endif
		}
		// A vertex or index buffer view of size 0 covers the rest of the buffer from its offset, as on Vulkan (VK_WHOLE_SIZE). D3D12 reads
		// a view of size 0 as empty: every index fetched is 0 (each triangle degenerate, nothing rasterized).
		static UINT Dx12WholeViewBytes(const Dx12Resource& a_buffer, uint64_t a_offset) noexcept {
			const uint64_t width = a_buffer.packed ? a_buffer.buf.size : a_buffer.res->GetDesc().Width;
			return a_offset < width ? static_cast<UINT>((std::min<uint64_t>)(width - a_offset, UINT32_MAX)) : 0u;
		}
		static void cl_setVB(CommandList* cl, uint32_t startSlot, uint32_t numViews, VertexBufferView* pBufferViews) noexcept {
			auto* l = dx12_detail::CL(cl);
			std::vector<D3D12_VERTEX_BUFFER_VIEW> views; views.resize(numViews);
			auto* dev = l->dev;
			for (uint32_t i = 0; i < numViews; ++i) {
				if (auto* B = dev->resources.get(pBufferViews[i].buffer)) {
					Dx12KeptBake(l, pBufferViews[i].buffer, B, "vertex buffer");
					views[i].BufferLocation = B->BufferAddress() + pBufferViews[i].offset;
					views[i].SizeInBytes = pBufferViews[i].sizeBytes ? pBufferViews[i].sizeBytes : Dx12WholeViewBytes(*B, pBufferViews[i].offset);
					views[i].StrideInBytes = pBufferViews[i].stride;
				}
			}
			l->cl->IASetVertexBuffers(startSlot, (UINT)numViews, views.data());
		}
		static void cl_setIB(CommandList* cl, const IndexBufferView& view) noexcept {
			auto* l = dx12_detail::CL(cl);
			auto* dev = l->dev;
			if (auto* B = dev->resources.get(view.buffer)) {
				Dx12KeptBake(l, view.buffer, B, "index buffer");
				D3D12_INDEX_BUFFER_VIEW ibv{};
				ibv.BufferLocation = B->BufferAddress() + view.offset;
				ibv.SizeInBytes = view.sizeBytes ? view.sizeBytes : Dx12WholeViewBytes(*B, view.offset);
				ibv.Format = ToDxgi(view.format);
				l->cl->IASetIndexBuffer(&ibv);
			}
		}
		static void cl_draw(CommandList* cl, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi) noexcept {
			auto* l = dx12_detail::CL(cl);
			Dx12NoteCommand(l, "Draw(vertices, instances, firstVertex)", vc, ic, fv);
			l->cl->DrawInstanced(vc, ic, fv, fi);
		}
		static void cl_drawIndexed(CommandList* cl, uint32_t ic, uint32_t inst, uint32_t firstIdx, int32_t vtxOff, uint32_t firstInst) noexcept {
			auto* l = dx12_detail::CL(cl);
			Dx12NoteCommand(l, "DrawIndexed(indices, instances, firstIndex)", ic, inst, firstIdx);
			l->cl->DrawIndexedInstanced(ic, inst, firstIdx, vtxOff, firstInst);
		}
		static void cl_dispatch(CommandList* cl, uint32_t x, uint32_t y, uint32_t z) noexcept {
			auto* l = dx12_detail::CL(cl);
			Dx12NoteCommand(l, "Dispatch(x, y, z)", x, y, z);
			l->cl->Dispatch(x, y, z);
		}

		static void cl_buildAccelerationStructures(CommandList* cl, const AccelerationStructureBuildDesc* descs, uint32_t count) noexcept {
			if (DxRejectInBundle(cl, "an acceleration structure operation")) {
				return;
			}
			auto* list = dx12_detail::CL(cl);
			if (!list || !list->cl || (!descs && count != 0)) {
				BreakIfDebugging();
				return;
			}

			for (uint32_t index = 0; index < count; ++index) {
				const AccelerationStructureBuildDesc& desc = descs[index];
				Dx12BuildInputsStorage inputs{};
				if (!Dx12FillBuildInputs(list->dev, desc.inputs, inputs)) {
					BreakIfDebugging();
					return;
				}

				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC native{};
				native.Inputs = inputs.inputs;
				if (desc.mode == RayTracingAccelerationStructureBuildMode::Update) {
					native.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
					native.SourceAccelerationStructureData = Dx12AccelerationStructureAddress(list->dev, desc.source);
					if (native.SourceAccelerationStructureData == 0) {
						BreakIfDebugging();
						return;
					}
				}
				native.DestAccelerationStructureData = Dx12AccelerationStructureAddress(list->dev, desc.destination);
				native.ScratchAccelerationStructureData = Dx12BufferAddress(list->dev, desc.scratch);
				if (native.DestAccelerationStructureData == 0 || native.ScratchAccelerationStructureData == 0) {
					BreakIfDebugging();
					return;
				}

				list->cl->BuildRaytracingAccelerationStructure(&native, 0, nullptr);
			}
		}

		static void cl_buildOpacityMicromapArrays(CommandList* cl, const RayTracingOpacityMicromapArrayBuildDesc* descs, uint32_t count) noexcept {
			if (DxRejectInBundle(cl, "an opacity micromap array build")) {
				return;
			}
			auto* list = dx12_detail::CL(cl);
			if (!list || !list->cl || (!descs && count != 0)) {
				BreakIfDebugging();
				return;
			}

			for (uint32_t index = 0; index < count; ++index) {
				const RayTracingOpacityMicromapArrayBuildDesc& desc = descs[index];
				Dx12OmmInputsStorage storage{};
				if (!Dx12FillOmmInputs(desc.inputs, storage)) {
					spdlog::error("DX12 BuildOpacityMicromapArrays: empty histogram");
					BreakIfDebugging();
					return;
				}
				storage.array.InputBuffer = Dx12BufferAddress(list->dev, desc.inputBuffer);
				storage.array.PerOmmDescs.StartAddress = Dx12BufferAddress(list->dev, GpuBufferAddress{ desc.perOmmDescs.buffer, desc.perOmmDescs.offset });
				storage.array.PerOmmDescs.StrideInBytes = desc.perOmmDescs.stride != 0 ? desc.perOmmDescs.stride : sizeof(D3D12_RAYTRACING_OPACITY_MICROMAP_DESC);

				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC native{};
				native.Inputs = storage.inputs;
				native.DestAccelerationStructureData = Dx12BufferAddress(list->dev, desc.destination);
				native.ScratchAccelerationStructureData = Dx12BufferAddress(list->dev, desc.scratch);
				if (storage.array.InputBuffer == 0 || storage.array.PerOmmDescs.StartAddress == 0 || native.DestAccelerationStructureData == 0 || native.ScratchAccelerationStructureData == 0
					|| (native.DestAccelerationStructureData % D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_BYTE_ALIGNMENT) != 0
					|| (storage.array.InputBuffer % D3D12_RAYTRACING_OPACITY_MICROMAP_ARRAY_BYTE_ALIGNMENT) != 0
					|| (storage.array.PerOmmDescs.StartAddress % D3D12_RAYTRACING_OPACITY_MICROMAP_DESCS_BYTE_ALIGNMENT) != 0) {
					spdlog::error("DX12 BuildOpacityMicromapArrays: missing or misaligned address (destination and input 128-byte, descs 4-byte)");
					BreakIfDebugging();
					return;
				}
				list->cl->BuildRaytracingAccelerationStructure(&native, 0, nullptr);
			}
		}

		static void cl_copyAccelerationStructure(CommandList* cl, const AccelerationStructureCopyDesc& desc) noexcept {
			if (DxRejectInBundle(cl, "an acceleration structure operation")) {
				return;
			}
			auto* list = dx12_detail::CL(cl);
			if (!list || !list->cl) {
				BreakIfDebugging();
				return;
			}

			D3D12_GPU_VIRTUAL_ADDRESS dst = 0;
			D3D12_GPU_VIRTUAL_ADDRESS src = 0;
			switch (desc.mode) {
			case RayTracingAccelerationStructureCopyMode::Serialize:
				dst = Dx12BufferAddress(list->dev, desc.destinationBuffer);
				src = Dx12AccelerationStructureAddress(list->dev, desc.source);
				break;
			case RayTracingAccelerationStructureCopyMode::Deserialize:
				dst = Dx12AccelerationStructureAddress(list->dev, desc.destination);
				src = Dx12BufferAddress(list->dev, desc.sourceBuffer);
				break;
			case RayTracingAccelerationStructureCopyMode::Clone:
			case RayTracingAccelerationStructureCopyMode::Compact:
			default:
				dst = Dx12AccelerationStructureAddress(list->dev, desc.destination);
				src = Dx12AccelerationStructureAddress(list->dev, desc.source);
				break;
			}

			if (dst == 0 || src == 0) {
				BreakIfDebugging();
				return;
			}
			list->cl->CopyRaytracingAccelerationStructure(dst, src, Dx12AsCopyMode(desc.mode));
		}

		static void cl_writeAccelerationStructureProperties(CommandList* cl, const AccelerationStructurePropertiesDesc& desc) noexcept {
			if (DxRejectInBundle(cl, "an acceleration structure operation")) {
				return;
			}
			auto* list = dx12_detail::CL(cl);
			if (!list || !list->cl || desc.accelerationStructures.size == 0) {
				BreakIfDebugging();
				return;
			}

			const D3D12_GPU_VIRTUAL_ADDRESS destination = Dx12BufferAddress(list->dev, desc.destinationBuffer);
			if (destination == 0) {
				BreakIfDebugging();
				return;
			}

			std::vector<D3D12_GPU_VIRTUAL_ADDRESS> sources;
			sources.reserve(desc.accelerationStructures.size);
			for (const AccelerationStructureHandle handle : desc.accelerationStructures) {
				const D3D12_GPU_VIRTUAL_ADDRESS address = Dx12AccelerationStructureAddress(list->dev, handle);
				if (address == 0) {
					BreakIfDebugging();
					return;
				}
				sources.push_back(address);
			}

			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC native{};
			native.DestBuffer = destination;
			native.InfoType = Dx12AsPropertyType(desc.property);
			list->cl->EmitRaytracingAccelerationStructurePostbuildInfo(&native, static_cast<UINT>(sources.size()), sources.data());
		}

		static void cl_traceRays(CommandList* cl, const RayTracingDispatchDesc& desc) noexcept {
			auto* list = dx12_detail::CL(cl);
			if (!list || !list->cl || desc.width == 0 || desc.height == 0 || desc.depth == 0) {
				BreakIfDebugging();
				return;
			}

			auto fillRequiredRecord = [&](const RayTracingShaderTableRegion& region, D3D12_GPU_VIRTUAL_ADDRESS_RANGE& out) noexcept -> bool {
				if (region.size == 0 || !region.buffer.valid()) return false;
				const D3D12_GPU_VIRTUAL_ADDRESS address = Dx12BufferAddress(list->dev, GpuBufferAddress{ region.buffer, region.offset });
				if (address == 0) return false;
				out.StartAddress = address;
				out.SizeInBytes = region.size;
				return true;
			};

			auto fillOptionalTable = [&](const RayTracingShaderTableRegion& region, D3D12_GPU_VIRTUAL_ADDRESS_RANGE_AND_STRIDE& out) noexcept -> bool {
				if (region.size == 0) return true;
				if (!region.buffer.valid() || region.stride == 0) return false;
				const D3D12_GPU_VIRTUAL_ADDRESS address = Dx12BufferAddress(list->dev, GpuBufferAddress{ region.buffer, region.offset });
				if (address == 0) return false;
				out.StartAddress = address;
				out.SizeInBytes = region.size;
				out.StrideInBytes = region.stride;
				return true;
			};

			D3D12_DISPATCH_RAYS_DESC native{};
			if (!fillRequiredRecord(desc.rayGenerationShaderTable, native.RayGenerationShaderRecord) ||
				!fillOptionalTable(desc.missShaderTable, native.MissShaderTable) ||
				!fillOptionalTable(desc.hitGroupTable, native.HitGroupTable) ||
				!fillOptionalTable(desc.callableShaderTable, native.CallableShaderTable)) {
				BreakIfDebugging();
				return;
			}
			native.Width = desc.width;
			native.Height = desc.height;
			native.Depth = desc.depth;
			list->cl->DispatchRays(&native);
		}

		static void cl_traceRaysIndirect(CommandList* cl, const RayTracingDispatchIndirectDesc& desc) noexcept {
			auto* list = dx12_detail::CL(cl);
			if (!list || !list->cl || !list->dev || !desc.dispatchRaysDescBuffer.buffer.valid()) {
				BreakIfDebugging();
				return;
			}

			Dx12Resource* argumentBuffer = list->dev->resources.get(desc.dispatchRaysDescBuffer.buffer);
			ID3D12CommandSignature* signature = Dx12DispatchRaysIndirectSignature(list->dev);
			if (!argumentBuffer || !argumentBuffer->res || !signature) {
				BreakIfDebugging();
				return;
			}

			list->cl->ExecuteIndirect(signature, 1, argumentBuffer->res.Get(), argumentBuffer->BufferOffset() + desc.dispatchRaysDescBuffer.offset, nullptr, 0);
		}

		static D3D12_GPU_VIRTUAL_ADDRESS_AND_STRIDE Dx12BufferAddressAndStride(Dx12Device* impl, GpuBufferStridedRange range) noexcept {
			D3D12_GPU_VIRTUAL_ADDRESS_AND_STRIDE out{};
			out.StartAddress = Dx12BufferAddress(impl, GpuBufferAddress{ range.buffer, range.offset });
			out.StrideInBytes = range.stride;
			return out;
		}

		static void cl_executeIndirectRtasOperations(CommandList* cl, const RayTracingRtasOperationDesc* descs, uint32_t count) noexcept {
			auto* list = dx12_detail::CL(cl);
			auto* impl = list ? list->dev : nullptr;
			if (!list || !impl || (!descs && count != 0) || !list->clRaytracing2) {
				BreakIfDebugging();
				return;
			}
			if (DxRejectInBundle(cl, "ExecuteIndirectRtasOperations")) {
				return;
			}

			for (uint32_t operationIndex = 0; operationIndex < count; ++operationIndex) {
				const RayTracingRtasOperationDesc& desc = descs[operationIndex];
				Dx12RtasInputStorage storage{};
				if (!Dx12FillRtasInputs(desc.inputs, &desc.partitionedTopLevel.input, storage)) {
					spdlog::error("DX12 ExecuteIndirectRtasOperations: invalid inputs for operation type {}", static_cast<uint32_t>(desc.inputs.operationType));
					BreakIfDebugging();
					return;
				}

				D3D12_RTAS_OPERATION_DESC native{};
				native.Inputs = storage.inputs;
				D3D12_RTAS_BATCHED_OPERATION_DATA batched{};
				D3D12_RTAS_PARTITIONED_TLAS_OPERATION_DATA partitioned{};
				if (desc.inputs.operationType == RayTracingRtasOperationType::BuildPartitionedTopLevel) {
					partitioned.SourceAccelerationStructureData = Dx12BufferAddress(impl, desc.partitionedTopLevel.srcAccelerationStructureData);
					partitioned.DestAccelerationStructureData = Dx12BufferAddress(impl, desc.partitionedTopLevel.dstAccelerationStructureData);
					partitioned.ScratchAccelerationStructureData = Dx12BufferAddress(impl, desc.partitionedTopLevel.scratchData);
					partitioned.IndirectPartitionedTlasOps = Dx12BufferAddress(impl, desc.partitionedTopLevel.srcInfos);
					partitioned.IndirectPartitionedTlasOpCount = Dx12BufferAddress(impl, desc.partitionedTopLevel.srcInfosCount);
					native.pPartitionedTlasOperationData = &partitioned;
				}
				else {
					batched.AddressResolutionFlags = static_cast<D3D12_RTAS_OPERATION_ADDRESS_RESOLUTION_FLAGS>(desc.batched.addressResolutionFlags);
					batched.BatchResultData = Dx12BufferAddress(impl, desc.batched.dstImplicitData);
					batched.BatchScratchData = Dx12BufferAddress(impl, desc.batched.scratchData);
					batched.ResultAddressArray = Dx12BufferAddressAndStride(impl, desc.batched.dstAddressesArray);
					batched.ResultSizeArray = Dx12BufferAddressAndStride(impl, desc.batched.dstSizesArray);
					batched.IndirectArgumentArray = Dx12BufferAddressAndStride(impl, desc.batched.srcInfosArray);
					batched.IndirectArgumentArraySize = Dx12BufferAddress(impl, desc.batched.srcInfosCount);
					batched.ToolsInfo = 0;
					native.pBatchedOperationData = &batched;
				}
				list->clRaytracing2->ExecuteIndirectRTASOperations(1u, &native, D3D12_EXECUTE_INDIRECT_RTAS_OPERATIONS_FLAG_NONE);
			}
		}

		static void cl_clearRTV_slot(CommandList* c, DescriptorSlot s, const rhi::ClearValue& cv) noexcept {
			if (DxRejectInBundle(c, "a clear")) {
				return;
			}
			auto* impl = dx12_detail::CL(c);
			if (!impl) {
				BreakIfDebugging();
				return;
			}
			D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
			if (!DxGetDstCpu(impl->dev, s, cpu, D3D12_DESCRIPTOR_HEAP_TYPE_RTV)) {
				BreakIfDebugging();
				return;
			}

			float rgba[4] = { cv.rgba[0], cv.rgba[1], cv.rgba[2], cv.rgba[3] };
			Dx12NoteCommand(impl, "ClearRenderTargetView(descriptor, -, -)", cpu.ptr);
			impl->cl->ClearRenderTargetView(cpu, rgba, 0, nullptr);
		}

		static void cl_clearDSV_slot(CommandList* c, DescriptorSlot s,
			bool clearDepth, bool clearStencil,
			float depth, uint8_t stencil) noexcept
		{
			if (DxRejectInBundle(c, "a clear")) {
				return;
			}
			auto* impl = dx12_detail::CL(c);
			if (!impl) {
				BreakIfDebugging();
				return;
			}
			D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
			if (!DxGetDstCpu(impl->dev, s, cpu, D3D12_DESCRIPTOR_HEAP_TYPE_DSV)) {
				BreakIfDebugging();
				return;
			}

			D3D12_CLEAR_FLAGS flags = (D3D12_CLEAR_FLAGS)0;
			if (clearDepth)   flags |= D3D12_CLEAR_FLAG_DEPTH;
			if (clearStencil) flags |= D3D12_CLEAR_FLAG_STENCIL;

			Dx12NoteCommand(impl, "ClearDepthStencilView(descriptor, flags, -)", cpu.ptr, static_cast<uint64_t>(flags));
			impl->cl->ClearDepthStencilView(cpu, flags, depth, stencil, 0, nullptr);
		}
		static void cl_executeIndirect(
			CommandList* cl,
			CommandSignatureHandle sigH,
			ResourceHandle argBufH, uint64_t argOff,
			ResourceHandle cntBufH, uint64_t cntOff,
			uint32_t maxCount) noexcept
		{
			ZoneScopedN("RHI.DX12.ExecuteIndirect");
			if (!cl || !cl->impl) {
				BreakIfDebugging();
				return;
			}

			auto* l = dx12_detail::CL(cl);
			auto* dev = l->dev;
			if (!dev) {
				BreakIfDebugging();
				return;
			}

			auto* S = dev->commandSignatures.get(sigH);
			if (!S || !S->sig) {
				BreakIfDebugging();
				return;
			}

			auto* argB = dev->resources.get(argBufH);
			if (!argB || !argB->res) {
				BreakIfDebugging();
				return;
			}

			ID3D12Resource* cntRes = nullptr;
			uint64_t cntBase = 0;
			if (cntBufH.valid()) {
				auto* c = dev->resources.get(cntBufH);
				if (c && c->res) {
					cntRes = c->res.Get();
					cntBase = c->BufferOffset();
				}
				// The count is a 32-bit value at cntOff, on 4 bytes, inside the buffer; anything else fails the list at Close.
				if (c && c->res && (c->kind != Dx12ResourceKind::Buffer || cntOff % 4 != 0 || cntOff > c->buf.size || c->buf.size - cntOff < 4)) {
					static std::atomic<uint32_t> reports{ 0 };
					if (Dx12ReportSkipped(reports))
						spdlog::error("DX12 ExecuteIndirect skipped: the count buffer '{}' ({} bytes) cannot hold a count at offset {}; list '{}', label '{}'",
							Dx12BufferName(*c), c->kind == Dx12ResourceKind::Buffer ? c->buf.size : 0, cntOff, l->debugName, Dx12OpenLabel(*l));
					return;
				}
			}

			// D3D12 rejects the entire command list at Close when an indirect
			// packet describes no complete command.  Empty producer buffers are a
			// normal result for culled/bootstrapping frames, so make that packet a
			// no-op at the backend boundary and diagnose genuinely bad offsets.
			// The last command needs only its own arguments, not a whole stride: D3D12 reads the arguments from the start of
			// each stride, so a record may keep other data after them.
			const uint64_t argumentBytes = maxCount == 0 ? 0 : static_cast<uint64_t>(S->stride) * (maxCount - 1) + S->commandBytes;
			if (argOff > argB->buf.size || argumentBytes > argB->buf.size - argOff) {
				spdlog::warn(
					"DX12 ExecuteIndirect skipped undersized argument buffer '{}': handle={} generation={} size={} offset={} stride={} count={}; list '{}', label '{}'",
					Dx12BufferName(*argB), argBufH.index, argBufH.generation, argB->buf.size, argOff, S->stride, maxCount, l->debugName,
					Dx12OpenLabel(*l));
				return;
			}

#if BUILD_MODE == BUILD_DEBUG
			if (l->boundPipeline == nullptr) {
				BreakIfDebugging();
			}
#endif

			Dx12NoteCommand(l, "ExecuteIndirect(argument offset, max count, count offset)", argOff, maxCount, cntRes ? cntOff : UINT64_MAX);
			Dx12KeptBake(l, argBufH, argB, "indirect arguments");
			if (cntRes)
				Dx12KeptBake(l, cntBufH, dev->resources.get(cntBufH), "indirect count");
			Dx12TapIndirect(l, argBufH, argB, argOff, argumentBytes, maxCount, cntBufH, cntRes != nullptr, cntOff);
			if (Dx12SubmitLogEnabled() && l->indirects.size() < Dx12CommandList::kIndirects) {
				try {
					auto& record = l->indirects.emplace_back(Dx12CommandList::IndirectRecord{ argB->res, argB->BufferOffset() + argOff, S->commandBytes, maxCount,
						cntRes != nullptr, Dx12OpenLabel(*l) });
					record.stride = S->stride;
					if (cntRes) {
						record.count = cntRes;
						if (const auto* c = dev->resources.get(cntBufH)) record.countOffset = c->BufferOffset() + cntOff;
					}
				} catch (...) {
				}
			}
			l->cl->ExecuteIndirect(
				S->sig.Get(),
				maxCount,
				argB->res.Get(), argB->BufferOffset() + argOff,
				cntRes, cntBase + cntOff);
			// A signature that sets root constants leaves the root arguments undefined after the call (the D3D12 spec): the 32-bit
			// constants pushed under the layout are set again, so the next draw reads what was pushed, not what the last command set.
			if (S->setsRootConstants) {
				for (const auto& entry : l->rootConstantValues) {
					if (entry.values.empty()) {
						continue;
					}
					if (entry.graphics) {
						l->cl->SetGraphicsRoot32BitConstants(entry.rootIndex, static_cast<UINT>(entry.values.size()), entry.values.data(), 0);
					}
					if (entry.compute) {
						l->cl->SetComputeRoot32BitConstants(entry.rootIndex, static_cast<UINT>(entry.values.size()), entry.values.data(), 0);
					}
				}
				Dx12SetPushIndexTables(l);
			}
			if (S->setsRootConstants || S->setsConstantBuffers) {
				Dx12SetPushAddressBuffers(l);
			}
		}
		static void cl_setDescriptorHeaps(CommandList* cl, DescriptorHeapHandle csu, std::optional<DescriptorHeapHandle> samp) noexcept {
			ZoneScopedN("RHI.DX12.SetDescriptorHeaps");
			auto* l = dx12_detail::CL(cl);
			auto* dev = l->dev;

			ID3D12DescriptorHeap* heaps[2]{};
			UINT n = 0;
			if (auto* H = dev->descHeaps.get(csu)) {
				heaps[n++] = H->heap.Get();
				if (H->shaderVisible && H->type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV) {
					l->csuHeapGpuStart = H->gpuStart;
					l->csuHeapIncrement = H->inc;
					Dx12TapSetHeap(l, *H);
					if (Dx12KeptListCheckMode() > 0) {
						l->csuHeapCpuStart = H->cpuStart;
						l->csuHeapCapacity = H->heap->GetDesc().NumDescriptors;
					}
				}
			}
			if (samp.has_value()) {
				if (auto* H = dev->descHeaps.get(samp.value())) {
					heaps[n++] = H->heap.Get();
				}
			}
			if (n) {
				l->cl->SetDescriptorHeaps(n, heaps);
				Dx12CaptureHeaps(l, heaps, csu, samp);
				Dx12SetPushIndexTables(l);
			}
		}

		static void cl_barrier(CommandList* cl, const BarrierBatch& b) noexcept {
			ZoneScopedN("RHI.DX12.Barriers");
			if (DxRejectInBundle(cl, "a barrier")) {
				return;
			}
			if (!cl || !cl->impl) {
				BreakIfDebugging();
				return;
			}
			auto* l = dx12_detail::CL(cl);
			auto* dev = l->dev;
			if (!dev) {
				BreakIfDebugging();
				return;
			}

			// Enhanced texture-barrier layouts are command-queue specific.  COPY
			// command lists do not accept the generic COPY_SOURCE/COPY_DEST layouts;
			// textures copied by a copy queue remain in COMMON.  The access/sync
			// scopes still describe the ordering of the copy operation.
			// Enhanced barriers take no access with no sync: a side whose sync is NONE gets NO_ACCESS (a return to Common for no
			// later user, a first use after nothing), as the debug layer requires.
			const auto noSyncNoAccess = [](auto& barrier) noexcept {
				if (barrier.SyncBefore == D3D12_BARRIER_SYNC_NONE)
					barrier.AccessBefore = D3D12_BARRIER_ACCESS_NO_ACCESS;
				if (barrier.SyncAfter == D3D12_BARRIER_SYNC_NONE)
					barrier.AccessAfter = D3D12_BARRIER_ACCESS_NO_ACCESS;
			};
			auto textureLayout = [l](ResourceLayout layout) noexcept {
				if (l->type == D3D12_COMMAND_LIST_TYPE_COPY &&
					(layout == ResourceLayout::CopySource || layout == ResourceLayout::CopyDest)) {
					return D3D12_BARRIER_LAYOUT_COMMON;
				}
				return ToDX(layout);
			};

			// Command recording is non-reentrant on a thread. Reuse translation
			// storage so parallel recording does not allocate and free several small
			// vectors for every barrier call through the process heap.
			static thread_local std::vector<D3D12_TEXTURE_BARRIER> tex;
			static thread_local std::vector<D3D12_TEXTURE_BARRIER> initialise;
			static thread_local std::vector<D3D12_BUFFER_BARRIER>  buf;
			static thread_local std::vector<D3D12_GLOBAL_BARRIER>  glob;
			Dx12TapBarrierCall(l);
			tex.clear();
			initialise.clear();
			buf.clear();
			glob.clear();

			tex.reserve(b.textures.size);
			buf.reserve(b.buffers.size);
			glob.reserve(b.globals.size);

			// A compute or copy list rejects graphics-only accesses and syncs at Close (E_INVALIDARG; the debug layer's id 1332).
			// The graph names a resource's next use whatever queue records the barrier (a buffer a later draw reads as vertices),
			// so the bits this list type cannot take are dropped: the queue that draws orders its own use.
			const auto listTypeScope = [&](auto& barrier) {
				D3D12_BARRIER_SYNC syncAllowed = static_cast<D3D12_BARRIER_SYNC>(~0u);
				D3D12_BARRIER_ACCESS accessAllowed = static_cast<D3D12_BARRIER_ACCESS>(~0u);
				if (l->type == D3D12_COMMAND_LIST_TYPE_COMPUTE) {
					syncAllowed = static_cast<D3D12_BARRIER_SYNC>(~(D3D12_BARRIER_SYNC_DRAW | D3D12_BARRIER_SYNC_INDEX_INPUT | D3D12_BARRIER_SYNC_VERTEX_SHADING |
						D3D12_BARRIER_SYNC_PIXEL_SHADING | D3D12_BARRIER_SYNC_DEPTH_STENCIL | D3D12_BARRIER_SYNC_RENDER_TARGET | D3D12_BARRIER_SYNC_RESOLVE));
					accessAllowed = static_cast<D3D12_BARRIER_ACCESS>(~(D3D12_BARRIER_ACCESS_VERTEX_BUFFER | D3D12_BARRIER_ACCESS_INDEX_BUFFER |
						D3D12_BARRIER_ACCESS_RENDER_TARGET | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE |
						D3D12_BARRIER_ACCESS_STREAM_OUTPUT | D3D12_BARRIER_ACCESS_RESOLVE_SOURCE | D3D12_BARRIER_ACCESS_RESOLVE_DEST |
						D3D12_BARRIER_ACCESS_SHADING_RATE_SOURCE));
				} else if (l->type == D3D12_COMMAND_LIST_TYPE_COPY) {
					syncAllowed = static_cast<D3D12_BARRIER_SYNC>(D3D12_BARRIER_SYNC_ALL | D3D12_BARRIER_SYNC_COPY);
					accessAllowed = static_cast<D3D12_BARRIER_ACCESS>(D3D12_BARRIER_ACCESS_COPY_SOURCE | D3D12_BARRIER_ACCESS_COPY_DEST);
				} else {
					return;
				}
				const auto scope = [&](D3D12_BARRIER_SYNC& sync, D3D12_BARRIER_ACCESS& access) {
					const auto before = std::pair{ sync, access };
					if (sync != D3D12_BARRIER_SYNC_NONE && (sync & ~syncAllowed)) {
						const auto kept = static_cast<D3D12_BARRIER_SYNC>(sync & syncAllowed);
						// Nothing left of a graphics-only sync: the list's whole scope stands in for it.
						sync = kept ? kept : D3D12_BARRIER_SYNC_ALL;
					}
					if (access != D3D12_BARRIER_ACCESS_NO_ACCESS && access != D3D12_BARRIER_ACCESS_COMMON && (access & ~accessAllowed)) {
						const auto kept = static_cast<D3D12_BARRIER_ACCESS>(access & accessAllowed);
						access = kept ? kept : D3D12_BARRIER_ACCESS_NO_ACCESS;
					}
					if (before != std::pair{ sync, access }) {
						static std::atomic_flag logged;
						if (!logged.test_and_set())
							spdlog::warn("D3D12 barrier: sync {:#x} / access {:#x} on a {} list scoped to {:#x} / {:#x} (bits that list type cannot take; logged once)",
								static_cast<uint32_t>(before.first), static_cast<uint32_t>(before.second), l->type == D3D12_COMMAND_LIST_TYPE_COPY ? "copy" : "compute",
								static_cast<uint32_t>(sync), static_cast<uint32_t>(access));
					}
				};
				scope(barrier.SyncBefore, barrier.AccessBefore);
				scope(barrier.SyncAfter, barrier.AccessAfter);
			};

			// BASICRHI_DX12_FULL_BARRIERS=1, a diagnostic: every barrier waits for and blocks all work (SYNC_ALL on each side that
			// has an access), so a missing or too narrow sync scope shows as a change in what the frame draws.
			static const bool fullBarriers = [] { const char* v = std::getenv("BASICRHI_DX12_FULL_BARRIERS"); return v && *v == '1'; }();
			const auto fullSync = [](auto& barrier) {
				if (!fullBarriers)
					return;
				if (barrier.AccessBefore != D3D12_BARRIER_ACCESS_NO_ACCESS || barrier.SyncBefore != D3D12_BARRIER_SYNC_NONE)
					barrier.SyncBefore = D3D12_BARRIER_SYNC_ALL;
				if (barrier.AccessAfter != D3D12_BARRIER_ACCESS_NO_ACCESS || barrier.SyncAfter != D3D12_BARRIER_SYNC_NONE)
					barrier.SyncAfter = D3D12_BARRIER_SYNC_ALL;
			};

			// Textures
			for (uint32_t i = 0; i < b.textures.size; ++i) {
				const auto& t = b.textures.data[i];
				auto* T = dev->resources.get(t.texture);
				if (!T || !T->res) continue;
				Dx12KeptBake(l, t.texture, T, "texture barrier");
				if (T->res->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
					BreakIfDebugging();
					continue;
				}
				// D3D12 has no queue-family ownership. An acquire that repeats its release (to Common; Vulkan pairs them exactly)
				// has nothing left to do: the release made the transition. Any other acquire carries the consumer's own transition
				// out of Common and records as an ordinary barrier.
				if (t.queueOwnership == QueueOwnership::Acquire && t.afterLayout == ResourceLayout::Common) continue;

				// Enhanced DISCARD applies to the affected subresource range, not only
				// to a whole texture. Suppressing it for a mip/layer subset leaves an
				// ordinary barrier whose LayoutBefore is UNDEFINED, which is invalid.
				const bool nativeDiscard = t.discard
					&& t.beforeLayout == ResourceLayout::Undefined;

				D3D12_TEXTURE_BARRIER tb{};
				// A discard keeps its before sync: an aliased texture's first use waits for the memory's previous occupant
				// (D3D12 allows a sync with NO_ACCESS). A discard with no before sync still waits for nothing.
				tb.SyncBefore = ToDX(t.beforeSync);
				tb.SyncAfter = ToDX(t.afterSync);
				tb.AccessBefore = ToDX(nativeDiscard ? ResourceAccessType::None : t.beforeAccess);
				tb.AccessAfter = ToDX(t.afterAccess);
				tb.LayoutBefore = textureLayout(t.beforeLayout);
				tb.LayoutAfter = textureLayout(t.afterLayout);
				tb.pResource = T->res.Get();
				tb.Subresources = ToDX(t.range);
				// A depth-stencil format's stencil is plane 1, with a layout of its own. A barrier on the texture's first plane alone
				// (the RHI's default range, one plane) moves the depth and leaves the stencil behind, which a stencil test or write
				// then finds in the old layout. It covers both planes.
				if (tb.Subresources.FirstPlane == 0 && tb.Subresources.NumPlanes == 1 &&
					(T->fmt == DXGI_FORMAT_D24_UNORM_S8_UINT || T->fmt == DXGI_FORMAT_R24G8_TYPELESS || T->fmt == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
						T->fmt == DXGI_FORMAT_R32G8X24_TYPELESS))
					tb.Subresources.NumPlanes = 2;
				tb.Flags = nativeDiscard ? D3D12_TEXTURE_BARRIER_FLAG_DISCARD : D3D12_TEXTURE_BARRIER_FLAG_NONE;
				fullSync(tb);
				noSyncNoAccess(tb);
				listTypeScope(tb);
				// The COMMON layout takes shader reads and copies only (a simultaneous-access texture takes any but the attachment
				// layouts'). An access it cannot take means the texture is used in COMMON where it needs a layout of its own: the bit
				// is dropped so the barrier is valid, and the first such use is logged with the texture.
				if (!(T->res->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS)) {
					const auto commonAccess = [&](D3D12_BARRIER_LAYOUT layout, D3D12_BARRIER_ACCESS& access, const char* side) {
						constexpr D3D12_BARRIER_ACCESS allowed = D3D12_BARRIER_ACCESS_SHADER_RESOURCE | D3D12_BARRIER_ACCESS_COPY_SOURCE | D3D12_BARRIER_ACCESS_COPY_DEST;
						if (layout != D3D12_BARRIER_LAYOUT_COMMON || access == D3D12_BARRIER_ACCESS_NO_ACCESS || !(access & ~allowed))
							return;
						static std::atomic_flag logged;
						if (!logged.test_and_set()) {
							spdlog::error("D3D12 barrier: access {:#x} {} of texture {} is not allowed in the COMMON layout; dropped to {:#x} (the texture needs its own "
								"layout for that use; logged once)",
								static_cast<uint32_t>(access), side, static_cast<const void*>(T->res.Get()), static_cast<uint32_t>(access & allowed));
						}
						access = static_cast<D3D12_BARRIER_ACCESS>(access & allowed);
					};
					commonAccess(tb.LayoutBefore, tb.AccessBefore, "before");
					commonAccess(tb.LayoutAfter, tb.AccessAfter, "after");
				}
				// A discard initialises a render or depth target only in a layout that writes it. Into any other layout (a first use
				// that copies, and may not run) the target would stay uninitialised, and D3D12 allows no other use of it then. It is
				// discarded as an attachment first and moved to its layout by a second barrier call.
				const auto targetFlags = T->res->GetDesc().Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
				if (nativeDiscard && targetFlags && l->type == D3D12_COMMAND_LIST_TYPE_DIRECT && tb.LayoutAfter != D3D12_BARRIER_LAYOUT_RENDER_TARGET &&
					tb.LayoutAfter != D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE && tb.LayoutAfter != D3D12_BARRIER_LAYOUT_UNORDERED_ACCESS) {
					const bool depth = (targetFlags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
					auto discard = tb;
					discard.SyncAfter = depth ? D3D12_BARRIER_SYNC_DEPTH_STENCIL : D3D12_BARRIER_SYNC_RENDER_TARGET;
					discard.AccessAfter = depth ? D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE : D3D12_BARRIER_ACCESS_RENDER_TARGET;
					discard.LayoutAfter = depth ? D3D12_BARRIER_LAYOUT_DEPTH_STENCIL_WRITE : D3D12_BARRIER_LAYOUT_RENDER_TARGET;
					initialise.push_back(discard);
					tb.SyncBefore = discard.SyncAfter;
					tb.AccessBefore = discard.AccessAfter;
					tb.LayoutBefore = discard.LayoutAfter;
					tb.Flags = D3D12_TEXTURE_BARRIER_FLAG_NONE;
				}
				// A discard split off for a render target or depth texture comes first: its before scope is the barrier's.
				const bool split = tb.Flags == D3D12_TEXTURE_BARRIER_FLAG_NONE && !initialise.empty() && initialise.back().pResource == tb.pResource;
				Dx12TapTextureBarrier(l, t.texture, T, split ? initialise.back() : tb, tb, targetFlags != 0);
				tex.push_back(tb);
			}

			// Buffers
			for (uint32_t i = 0; i < b.buffers.size; ++i) {
				const auto& br = b.buffers.data[i];
				// D3D12 buffers have neither layouts nor queue-family ownership: a
				// cross-queue handoff is COMMON promotion plus the fence the caller
				// already orders on. Ownership barriers exist for Vulkan only.
				if (br.queueOwnership != QueueOwnership::None) continue;
				auto* B = dev->resources.get(br.buffer);
				if (!B || !B->res) continue;
				Dx12KeptBake(l, br.buffer, B, "buffer barrier");
				const auto bufferDesc = B->res->GetDesc();
				if (bufferDesc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER) {
					BreakIfDebugging();
					continue;
				}
				// UPLOAD and READBACK resources have fixed D3D12 states and must not
				// participate in transition barriers. Imported resources do not always
				// carry their heap classification through the render-graph metadata, so
				// enforce the native API rule at the backend boundary as well.
				D3D12_HEAP_PROPERTIES heapProperties{};
				D3D12_HEAP_FLAGS heapFlags{};
				if (!B->reserved && SUCCEEDED(B->res->GetHeapProperties(&heapProperties, &heapFlags))
					&& (heapProperties.Type == D3D12_HEAP_TYPE_UPLOAD
						|| heapProperties.Type == D3D12_HEAP_TYPE_READBACK)) {
					continue;
				}

				D3D12_BUFFER_BARRIER bb{};
				// Enhanced buffer barriers have no discard operation.  Retain the
				// tracked before scopes even when prior contents are irrelevant.
				bb.SyncBefore = ToDX(br.beforeSync);
				bb.SyncAfter = ToDX(br.afterSync);
				bb.AccessBefore = ToDX(br.beforeAccess);
				bb.AccessAfter = ToDX(br.afterAccess);
				bb.pResource = B->res.Get();
				bb.Offset = br.offset;
				bb.Size = br.size;
				// A packed buffer's barrier covers its heap's shared buffer: D3D12 takes only whole buffers.
				if (B->packed) {
					bb.Offset = 0;
					bb.Size = UINT64_MAX;
				}
				// A buffer made without unordered access cannot name it in a barrier (E_INVALIDARG at Close; the debug layer's id
				// 1332). The graph names a buffer's uses whatever its flags, so the bit is dropped and the first such buffer logged.
				if (!(bufferDesc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) {
					const auto noUav = [&](D3D12_BARRIER_ACCESS& access) {
						if (access == D3D12_BARRIER_ACCESS_NO_ACCESS || !(access & D3D12_BARRIER_ACCESS_UNORDERED_ACCESS))
							return;
						static std::atomic_flag logged;
						if (!logged.test_and_set())
							spdlog::warn("D3D12 barrier: buffer {} has no unordered access; the access bit is dropped from its barrier (logged once)",
								static_cast<const void*>(B->res.Get()));
						access = static_cast<D3D12_BARRIER_ACCESS>(access & ~D3D12_BARRIER_ACCESS_UNORDERED_ACCESS);
					};
					noUav(bb.AccessBefore);
					noUav(bb.AccessAfter);
				}
				fullSync(bb);
				noSyncNoAccess(bb);
				listTypeScope(bb);
				Dx12TapBufferBarrier(l, br.buffer, B, bb);
				buf.push_back(bb);
			}

			// Globals
			for (uint32_t i = 0; i < b.globals.size; ++i) {
				const auto& g = b.globals.data[i];
				D3D12_GLOBAL_BARRIER gb{};
				gb.SyncBefore = ToDX(g.beforeSync);
				gb.SyncAfter = ToDX(g.afterSync);
				gb.AccessBefore = ToDX(g.beforeAccess);
				gb.AccessAfter = ToDX(g.afterAccess);
				fullSync(gb);
				noSyncNoAccess(gb);
				// A global barrier names no texture, so it cannot take the accesses bound to a layout (attachments, resolves, shading
				// rate): those images are ordered by their own texture barriers. What is left orders buffers, UAVs and copies.
				const auto globalAccess = [](D3D12_BARRIER_ACCESS& access) {
					constexpr D3D12_BARRIER_ACCESS layoutBound = D3D12_BARRIER_ACCESS_RENDER_TARGET | D3D12_BARRIER_ACCESS_DEPTH_STENCIL_READ |
						D3D12_BARRIER_ACCESS_DEPTH_STENCIL_WRITE | D3D12_BARRIER_ACCESS_RESOLVE_SOURCE | D3D12_BARRIER_ACCESS_RESOLVE_DEST |
						D3D12_BARRIER_ACCESS_SHADING_RATE_SOURCE;
					if (access == D3D12_BARRIER_ACCESS_NO_ACCESS || !(access & layoutBound))
						return;
					const auto kept = static_cast<D3D12_BARRIER_ACCESS>(access & ~layoutBound);
					access = kept ? kept : D3D12_BARRIER_ACCESS_NO_ACCESS;
				};
				globalAccess(gb.AccessBefore);
				globalAccess(gb.AccessAfter);
				listTypeScope(gb);
				glob.push_back(gb);
			}

			if (!initialise.empty()) {
				D3D12_BARRIER_GROUP g{};
				g.Type = D3D12_BARRIER_TYPE_TEXTURE;
				g.NumBarriers = (UINT)initialise.size();
				g.pTextureBarriers = initialise.data();
				Dx12NoteCommand(l, "Barrier(discards)", initialise.size());
				l->cl->Barrier(1, &g);
			}

			// There can be at most one group of each barrier kind. Keep this on the
			// stack; allocating this fixed-size container for every barrier batch
			// creates process-heap lock convoys under parallel recording.
			std::array<D3D12_BARRIER_GROUP, 3> groups{};
			UINT groupCount = 0;
			if (!buf.empty()) {
				D3D12_BARRIER_GROUP g{};
				g.Type = D3D12_BARRIER_TYPE_BUFFER;
				g.NumBarriers = (UINT)buf.size();
				g.pBufferBarriers = buf.data();
				groups[groupCount++] = g;
			}
			if (!tex.empty()) {
				D3D12_BARRIER_GROUP g{};
				g.Type = D3D12_BARRIER_TYPE_TEXTURE;
				g.NumBarriers = (UINT)tex.size();
				g.pTextureBarriers = tex.data();
				groups[groupCount++] = g;
			}
			if (!glob.empty()) {
				D3D12_BARRIER_GROUP g{};
				g.Type = D3D12_BARRIER_TYPE_GLOBAL;
				g.NumBarriers = (UINT)glob.size();
				g.pGlobalBarriers = glob.data();
				groups[groupCount++] = g;
			}

			Dx12CaptureBarriers(l, initialise, tex, buf, glob);
			if (groupCount != 0) {
				Dx12NoteCommand(l, "Barrier(textures, buffers, globals)", tex.size(), buf.size(), glob.size());
				l->cl->Barrier(groupCount, groups.data());
			}
		}

		static void cl_clearUavUint(CommandList* cl,
			const UavClearInfo& u,
			const UavClearUint& v) noexcept
		{
			if (DxRejectInBundle(cl, "a clear")) {
				return;
			}
			auto* rec = dx12_detail::CL(cl);
			auto* impl = rec ? rec->dev : nullptr;
			if (!rec || !impl) {
				BreakIfDebugging();
				return;
			}

			// Resolve the two matching descriptors
			D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
			D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
			if (!DxGetDstCpu(impl, u.cpuVisible, cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)) {
				BreakIfDebugging();
				return;
			}
			if (!DxGetDstGpu(impl, u.shaderVisible, gpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)) {
				BreakIfDebugging();
				return;
			}

			// Resource to clear
			ID3D12Resource* res = nullptr;
			if (const auto* target = impl->resources.get(u.resource.GetHandle())) {
				res = target->res.Get();
			}
			if (!res) {
				BreakIfDebugging();
				return;
			}

			// NOTE: caller must have bound the shader-visible heap via SetDescriptorHeaps()
			// and transitioned 'res' to UAV/UNORDERED_ACCESS
			Dx12NoteCommand(rec, "ClearUnorderedAccessViewUint(gpu descriptor, cpu descriptor, -)", gpu.ptr, cpu.ptr);
			rec->cl->ClearUnorderedAccessViewUint(gpu, cpu, res, v.v, 0, nullptr);
		}

		static void cl_clearUavFloat(CommandList* cl,
			const UavClearInfo& u,
			const UavClearFloat& v) noexcept
		{
			if (DxRejectInBundle(cl, "a clear")) {
				return;
			}
			auto* rec = dx12_detail::CL(cl);
			auto* impl = rec ? rec->dev : nullptr;
			if (!rec || !impl) {
				BreakIfDebugging();
				return;
			}

			D3D12_CPU_DESCRIPTOR_HANDLE cpu{};
			D3D12_GPU_DESCRIPTOR_HANDLE gpu{};
			if (!DxGetDstCpu(impl, u.cpuVisible, cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)) {
				BreakIfDebugging();
				return;
			}
			if (!DxGetDstGpu(impl, u.shaderVisible, gpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV)) {
				BreakIfDebugging();
				return;
			}

			ID3D12Resource* res = nullptr;
			if (const auto* target = impl->resources.get(u.resource.GetHandle())) {
				res = target->res.Get();
			}
			if (!res) {
				BreakIfDebugging();
				return;
			}

			rec->cl->ClearUnorderedAccessViewFloat(gpu, cpu, res, v.v, 0, nullptr);
		}

		static UINT Align256(UINT x) { return (x + 255u) & ~255u; }

		// texture -> buffer
		/**
		 * @brief Notes a copy between a buffer footprint and a texture, and logs a footprint D3D12 may refuse at Close (an offset not on 512
		 * bytes, a row pitch not on 256, or a start past the buffer). It is still recorded: runtimes with unrestricted copy pitches take it.
		 */
		static void Dx12NoteFootprintCopy(Dx12CommandList& a_list, const char* a_kind, const BufferTextureCopyFootprint& a_copy, UINT a_subresource,
			const Dx12Resource& a_buffer) noexcept {
			Dx12NoteCommand(&a_list, a_kind, a_copy.footprint.offset, a_copy.footprint.rowPitch, a_subresource);
			const bool misaligned = a_copy.footprint.offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT != 0 || a_copy.footprint.rowPitch % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT != 0;
			const bool outside = a_buffer.kind == Dx12ResourceKind::Buffer && a_copy.footprint.offset >= a_buffer.buf.size;
			if (!misaligned && !outside)
				return;
			static std::atomic<uint32_t> reports{ 0 };
			if (Dx12ReportSkipped(reports))
				spdlog::warn("DX12 {}: footprint offset {} row pitch {} ({}) in buffer '{}' ({} bytes); D3D12 may fail the list '{}' at Close; label '{}'", a_kind,
					a_copy.footprint.offset, a_copy.footprint.rowPitch, outside ? "starts past the buffer" : "not aligned to 512 / 256 bytes",
					Dx12BufferName(a_buffer), a_buffer.kind == Dx12ResourceKind::Buffer ? a_buffer.buf.size : 0, a_list.debugName, Dx12OpenLabel(a_list));
		}

		static void cl_copyTextureToBuffer(rhi::CommandList* cl, const rhi::BufferTextureCopyFootprint& r) noexcept {
			if (DxRejectInBundle(cl, "a copy")) {
				return;
			}
			auto* rec = dx12_detail::CL(cl);
			auto* impl = rec ? rec->dev : nullptr;
			if (!rec || !impl) {
				BreakIfDebugging();
				return;
			}

			auto* T = impl->resources.get(r.texture);
			auto* B = impl->resources.get(r.buffer);
			if (!T || !B || !T->res || !B->res) {
				BreakIfDebugging();
				return;
			}

			D3D12_TEXTURE_COPY_LOCATION dst{};
			dst.pResource = B->res.Get();
			dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			UINT subresource = 0;
			DXGI_FORMAT format = T->fmt;
			DxBufferCopyLocation(*impl, *T, r, subresource, format);
			dst.PlacedFootprint.Offset = B->BufferOffset() + r.footprint.offset;
			dst.PlacedFootprint.Footprint.Format = format;
			dst.PlacedFootprint.Footprint.Width = r.footprint.width;
			dst.PlacedFootprint.Footprint.Height = r.footprint.height;
			dst.PlacedFootprint.Footprint.Depth = r.footprint.depth;
			dst.PlacedFootprint.Footprint.RowPitch = r.footprint.rowPitch;

			D3D12_TEXTURE_COPY_LOCATION src{};
			src.pResource = T->res.Get();
			src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			src.SubresourceIndex = subresource;

			// The texture's region at (x, y, z) of the footprint's extent, into the footprint's start: the Vulkan backend's meaning of
			// the offset (vkCmdCopyImageToBuffer's imageOffset). A full-subresource copy has offset 0 and the subresource's extent.
			// Clamped to the mip: a block-compressed footprint rounds its extent up to whole blocks, past a small mip's edge. For a
			// block-compressed format the mip's own extent is rounded up to whole blocks too: D3D12 requires the source box on 4-texel
			// edges, and a 2x2 or 1x1 mip is stored as one block (an unaligned box fails the list at Close with E_INVALIDARG).
			const bool blockCompressed = (T->fmt >= DXGI_FORMAT_BC1_TYPELESS && T->fmt <= DXGI_FORMAT_BC5_SNORM)
				|| (T->fmt >= DXGI_FORMAT_BC6H_TYPELESS && T->fmt <= DXGI_FORMAT_BC7_UNORM_SRGB);
			const auto blockAligned = [blockCompressed](uint32_t extent) { return blockCompressed ? (extent + 3u) & ~3u : extent; };
			const uint32_t mipWidth = blockAligned((std::max)(T->tex.w >> r.mip, 1u));
			const uint32_t mipHeight = blockAligned((std::max)(T->tex.h >> r.mip, 1u));
			const uint32_t mipDepth = T->dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? (std::max)(uint32_t(T->tex.depth) >> r.mip, 1u) : 1u;
			const D3D12_BOX box{ r.x, r.y, r.z, (std::min)(r.x + r.footprint.width, mipWidth), (std::min)(r.y + r.footprint.height, mipHeight),
				(std::min)(r.z + (std::max)(r.footprint.depth, 1u), mipDepth) };
			Dx12NoteFootprintCopy(*rec, "CopyTextureToBuffer(buffer offset, row pitch, subresource)", r, src.SubresourceIndex, *B);
			rec->cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
		}

		// buffer -> texture (symmetric)
		static void cl_copyBufferToTexture(rhi::CommandList* cl, const rhi::BufferTextureCopyFootprint& r) noexcept {
			if (DxRejectInBundle(cl, "a copy")) {
				return;
			}
			auto* rec = dx12_detail::CL(cl);
			auto* impl = rec ? rec->dev : nullptr;
			if (!rec || !impl) {
				BreakIfDebugging();
				return;
			}

			auto* T = impl->resources.get(r.texture);
			auto* B = impl->resources.get(r.buffer);
			if (!T || !B || !T->res || !B->res) {
				BreakIfDebugging();
				return;
			}

			D3D12_TEXTURE_COPY_LOCATION src{};
			src.pResource = B->res.Get();
			src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			UINT subresource = 0;
			DXGI_FORMAT format = T->fmt;
			DxBufferCopyLocation(*impl, *T, r, subresource, format);
			src.PlacedFootprint.Offset = B->BufferOffset() + r.footprint.offset;
			src.PlacedFootprint.Footprint.Format = format;
			src.PlacedFootprint.Footprint.Width = r.footprint.width;
			src.PlacedFootprint.Footprint.Height = r.footprint.height;
			src.PlacedFootprint.Footprint.Depth = r.footprint.depth;
			src.PlacedFootprint.Footprint.RowPitch = r.footprint.rowPitch;

			D3D12_TEXTURE_COPY_LOCATION dst{};
			dst.pResource = T->res.Get();
			dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			dst.SubresourceIndex = subresource;

			Dx12NoteFootprintCopy(*rec, "CopyBufferToTexture(buffer offset, row pitch, subresource)", r, dst.SubresourceIndex, *B);
			rec->cl->CopyTextureRegion(&dst, r.x, r.y, r.z, &src, nullptr);
		}

		static void cl_copyTextureRegion(
			CommandList* cl,
			const TextureCopyRegion& dst,
			const TextureCopyRegion& src) noexcept
		{
			if (DxRejectInBundle(cl, "a copy")) {
				return;
			}
			auto* rec = dx12_detail::CL(cl);
			auto* impl = rec ? rec->dev : nullptr;
			if (!rec || !impl) {
				BreakIfDebugging();
				return;
			}

			auto* DstT = impl->resources.get(dst.texture);
			auto* SrcT = impl->resources.get(src.texture);
			if (!DstT || !SrcT || !DstT->res || !SrcT->res) {
				BreakIfDebugging();
				return;
			}


			// Build D3D12 copy locations
			D3D12_TEXTURE_COPY_LOCATION dxDst{};
			dxDst.pResource = DstT->res.Get();
			dxDst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			const UINT dstSlice = (DstT->dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? 0u : dst.arraySlice;
			dxDst.SubresourceIndex = CalcSubresourceFor(*DstT, dst.mip, dstSlice);

			D3D12_TEXTURE_COPY_LOCATION dxSrc{};
			dxSrc.pResource = SrcT->res.Get();
			dxSrc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			const UINT srcSlice = (SrcT->dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D) ? 0u : src.arraySlice;
			dxSrc.SubresourceIndex = CalcSubresourceFor(*SrcT, src.mip, srcSlice);

			// If width/height/depth are zero, treat them as "copy full mip slice from src starting at (src.x,src.y,src.z)"
			UINT srcW = src.width ? src.width : MipDim(SrcT->tex.w, src.mip);
			UINT srcH = src.height ? src.height : MipDim(SrcT->tex.h, src.mip);
			UINT srcD = src.depth ? src.depth : ((SrcT->dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
				? MipDim(SrcT->tex.depth, src.mip) : 1u);

			// Clamp box to the src subresource bounds just in case
			if (SrcT->dim != D3D12_RESOURCE_DIMENSION_TEXTURE3D) { srcD = 1; }

			D3D12_BOX srcBox{};
			srcBox.left = src.x;
			srcBox.top = src.y;
			srcBox.front = src.z;
			srcBox.right = src.x + srcW;
			srcBox.bottom = src.y + srcH;
			srcBox.back = src.z + srcD;

			Dx12NoteCommand(rec, "CopyTextureRegion(dst subresource, src subresource, width << 32 | height)", dxDst.SubresourceIndex, dxSrc.SubresourceIndex,
				(uint64_t(srcW) << 32) | srcH);
			if (auto* sink = notes::For(*cl)) sink->Copy(srcW, srcH);
			// A whole subresource (no offset, zero extent; a depth of 1 is the whole of a 2D one) is copied with no box: D3D12 then
			// copies the subresource as stored, which for a block-compressed mip smaller than a block (2x2, 1x1) is the whole block.
			// A box of the mip's own size is not a multiple of the block there, and the copy is invalid.
			const bool whole = !src.x && !src.y && !src.z && !src.width && !src.height &&
				(!src.depth || (src.depth == 1 && SrcT->dim != D3D12_RESOURCE_DIMENSION_TEXTURE3D));
			// Two depth-stencil textures copy both planes, as Vulkan copies every aspect. D3D12 copies depth and stencil only by the
			// whole subresource, so a region of the mip's size has no box either.
			const UINT planes = (std::min)(D3D12GetFormatPlaneCount(impl->pNativeDevice.Get(), DstT->res->GetDesc().Format),
				D3D12GetFormatPlaneCount(impl->pNativeDevice.Get(), SrcT->res->GetDesc().Format));
			const bool wholePlanes = planes > 1 && !src.x && !src.y && !src.z && srcW == MipDim(SrcT->tex.w, src.mip) && srcH == MipDim(SrcT->tex.h, src.mip);
			// NOTE: Resources must already be in COPY_SOURCE / COPY_DEST layouts respectively.
			for (UINT plane = 0; plane < (std::max)(planes, UINT(1)); ++plane) {
				if (plane) {
					dxDst.SubresourceIndex = D3D12CalcSubresource(dst.mip, dstSlice, plane, DstT->tex.mips, DstT->tex.arraySize);
					dxSrc.SubresourceIndex = D3D12CalcSubresource(src.mip, srcSlice, plane, SrcT->tex.mips, SrcT->tex.arraySize);
				}
				rec->cl->CopyTextureRegion(
					&dxDst,
					dst.x, dst.y, dst.z,   // destination offsets
					&dxSrc,
					whole || wholePlanes ? nullptr : &srcBox);
			}
		}

		static void cl_copyBufferRegion(CommandList* cl,
			ResourceHandle dst, uint64_t dstOffset,
			ResourceHandle src, uint64_t srcOffset,
			uint64_t numBytes) noexcept
		{
			if (DxRejectInBundle(cl, "a copy")) {
				return;
			}
			if (!cl || !cl->IsValid() || numBytes == 0) {
				BreakIfDebugging();
				return;
			}

			auto* rec = dx12_detail::CL(cl);
			auto* dev = rec->dev;
			if (!rec || !dev) {
				BreakIfDebugging();
				return;
			}

			// Look up buffer resources
			auto* D = dev->resources.get(dst);
			auto* S = dev->resources.get(src);
			if (!D || !S || !D->res || !S->res) {
				BreakIfDebugging();
				return;
			}
			Dx12KeptBake(rec, dst, D, "copy destination");
			Dx12KeptBake(rec, src, S, "copy source");

			// Out of either buffer's bounds, D3D12 fails the whole list at Close: skipped and named instead.
			if (D->kind == Dx12ResourceKind::Buffer && S->kind == Dx12ResourceKind::Buffer &&
				(dstOffset > D->buf.size || numBytes > D->buf.size - dstOffset || srcOffset > S->buf.size || numBytes > S->buf.size - srcOffset)) {
				static std::atomic<uint32_t> reports{ 0 };
				if (Dx12ReportSkipped(reports))
					spdlog::error("DX12 CopyBufferRegion skipped: {} bytes from '{}' ({} bytes) at {} into '{}' ({} bytes) at {} leave a buffer; list '{}', label '{}'",
						numBytes, Dx12BufferName(*S), S->buf.size, srcOffset, Dx12BufferName(*D), D->buf.size, dstOffset, rec->debugName,
						Dx12OpenLabel(*rec));
				return;
			}
			Dx12NoteCommand(rec, "CopyBufferRegion(dstOffset, srcOffset, bytes)", dstOffset, srcOffset, numBytes);
			// Required states (caller's responsibility via barriers):
			//   src:  COPY_SOURCE   (ResourceAccessType::CopySource / Layout::CopySource)
			//   dst:  COPY_DEST     (ResourceAccessType::CopyDest   / Layout::CopyDest)
			// D3D12 copies only between two resources. Two packed buffers of one heap share one, so the source is read through the
			// heap's second shared buffer, which aliases the first.
			ID3D12Resource* source = S->res.Get();
			if (S->packed && D->res.Get() == source) {
				source = Dx12HeapSpanAlias(dev, *S);
				if (!source) {
					static std::atomic<uint32_t> reports{ 0 };
					if (Dx12ReportSkipped(reports))
						spdlog::error("DX12 CopyBufferRegion skipped: '{}' and '{}' share a heap with no alias buffer; list '{}', label '{}'", Dx12BufferName(*S),
							Dx12BufferName(*D), rec->debugName, Dx12OpenLabel(*rec));
					return;
				}
			}
			rec->cl->CopyBufferRegion(
				D->res.Get(), D->BufferOffset() + dstOffset,
				source, S->BufferOffset() + srcOffset,
				numBytes);
		}

		static void cl_setName(CommandList* cl, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* l = dx12_detail::CL(cl);
			if (!l || !l->cl) {
				BreakIfDebugging();
				return;
			}
			l->debugName = n;
			l->cl->SetName(std::wstring(n, n + ::strlen(n)).c_str());
		}

		static void cl_setDebugInstrumentationContext(CommandList* cl, const char* passName, const char* techniquePath) noexcept {
			auto* impl = dx12_detail::CL(cl);
			if (!impl) {
				return;
			}

			impl->instrumentationPassName = passName ? passName : "";
			impl->instrumentationTechniquePath = techniquePath ? techniquePath : "";
		}

		static void cl_writeTimestamp(CommandList* cl, QueryPoolHandle pool, uint32_t index, Stage /*ignored*/) noexcept {
			if (DxRejectInBundle(cl, "a query")) {
				return;
			}
			auto* rec = dx12_detail::CL(cl);
			auto* impl = rec ? rec->dev : nullptr;
			if (!impl) {
				BreakIfDebugging();
				return;
			}

			auto* P = impl->queryPools.get(pool);
			if (!P || P->type != D3D12_QUERY_HEAP_TYPE_TIMESTAMP) {
				BreakIfDebugging();
				return;
			}
			if (index >= P->count) {
				static std::atomic<uint32_t> reports{ 0 };
				if (Dx12ReportSkipped(reports))
					spdlog::error("DX12 timestamp skipped: index {} past its heap of {}; list '{}', label '{}'", index, P->count, rec->debugName, Dx12OpenLabel(*rec));
				return;
			}
			Dx12NoteCommand(rec, "WriteTimestamp(index, heap size, -)", index, P->count);
			rec->cl->EndQuery(P->heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
		}

		static void cl_beginQuery(CommandList* cl, QueryPoolHandle pool, uint32_t index) noexcept {
			if (DxRejectInBundle(cl, "a query")) {
				return;
			}
			auto* rec = dx12_detail::CL(cl);
			auto* impl = rec ? rec->dev : nullptr;
			if (!impl) {
				BreakIfDebugging();
				return;
			}

			auto* P = impl->queryPools.get(pool);
			if (!P) {
				BreakIfDebugging();
				return;
			}
			if (index >= P->count) {
				static std::atomic<uint32_t> reports{ 0 };
				if (Dx12ReportSkipped(reports))
					spdlog::error("DX12 BeginQuery skipped: index {} past its heap of {}; list '{}', label '{}'", index, P->count, rec->debugName, Dx12OpenLabel(*rec));
				return;
			}
			Dx12NoteCommand(rec, "BeginQuery(index, heap type, -)", index, static_cast<uint64_t>(P->type));

			if (P->type == D3D12_QUERY_HEAP_TYPE_OCCLUSION) {
				rec->cl->BeginQuery(P->heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, index);
			}
			else if (P->type == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS) {
				rec->cl->BeginQuery(P->heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, index);
			}
			else if (P->type == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1) {
				rec->cl->BeginQuery(P->heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS1, index);
			}
		}

		static void cl_endQuery(CommandList* cl, QueryPoolHandle pool, uint32_t index) noexcept {
			if (DxRejectInBundle(cl, "a query")) {
				return;
			}
			auto* rec = dx12_detail::CL(cl);
			auto* impl = rec ? rec->dev : nullptr;
			if (!impl) {
				BreakIfDebugging();
				return;
			}

			auto* P = impl->queryPools.get(pool);
			if (!P) {
				BreakIfDebugging();
				return;
			}
			if (index >= P->count) {
				static std::atomic<uint32_t> reports{ 0 };
				if (Dx12ReportSkipped(reports))
					spdlog::error("DX12 EndQuery skipped: index {} past its heap of {}; list '{}', label '{}'", index, P->count, rec->debugName, Dx12OpenLabel(*rec));
				return;
			}
			Dx12NoteCommand(rec, "EndQuery(index, heap type, -)", index, static_cast<uint64_t>(P->type));

			if (P->type == D3D12_QUERY_HEAP_TYPE_OCCLUSION) {
				rec->cl->EndQuery(P->heap.Get(), D3D12_QUERY_TYPE_OCCLUSION, index);
			}
			else if (P->type == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS) {
				rec->cl->EndQuery(P->heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, index);
			}
			else if (P->type == D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1) {
				rec->cl->EndQuery(P->heap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS1, index);
			}
			else if (P->type == D3D12_QUERY_HEAP_TYPE_TIMESTAMP) {
				// no-op; timestamps use writeTimestamp (EndQuery(TIMESTAMP))
			}
		}

		static void cl_resolveQueryData(CommandList* cl,
			QueryPoolHandle pool,
			uint32_t firstQuery, uint32_t queryCount,
			ResourceHandle dst, uint64_t dstOffset) noexcept
		{
			if (DxRejectInBundle(cl, "a query")) {
				return;
			}
			auto* rec = dx12_detail::CL(cl);
			auto* impl = rec ? rec->dev : nullptr;
			if (!impl) {
				BreakIfDebugging();
				return;
			}

			auto* P = impl->queryPools.get(pool);
			if (!P) {
				BreakIfDebugging();
				return;
			}

			// Resolve to the given buffer (assumed COPY_DEST)
			auto* B = impl->resources.get(dst);
			if (!B || !B->res) {
				BreakIfDebugging();
				return;
			}

			D3D12_QUERY_TYPE type{};
			switch (P->type) {
			case D3D12_QUERY_HEAP_TYPE_TIMESTAMP:               type = D3D12_QUERY_TYPE_TIMESTAMP; break;
			case D3D12_QUERY_HEAP_TYPE_OCCLUSION:               type = D3D12_QUERY_TYPE_OCCLUSION; break;
			case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS:     type = D3D12_QUERY_TYPE_PIPELINE_STATISTICS; break;
			case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1:    type = D3D12_QUERY_TYPE_PIPELINE_STATISTICS1; break;
			default: return;
			}

			// The range inside the heap, the destination on 8 bytes and inside the buffer; anything else fails the list at Close.
			const uint64_t resultBytes = type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS) :
				type == D3D12_QUERY_TYPE_PIPELINE_STATISTICS1 ? sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1) : sizeof(uint64_t);
			const uint64_t bytes = resultBytes * queryCount;
			if (uint64_t(firstQuery) + queryCount > P->count || dstOffset % 8 != 0 ||
				(B->kind == Dx12ResourceKind::Buffer && (dstOffset > B->buf.size || bytes > B->buf.size - dstOffset))) {
				static std::atomic<uint32_t> reports{ 0 };
				if (Dx12ReportSkipped(reports))
					spdlog::error("DX12 ResolveQueryData skipped: queries {}..{} of a heap of {} into '{}' ({} bytes) at {}; list '{}', label '{}'", firstQuery,
						uint64_t(firstQuery) + queryCount, P->count, Dx12BufferName(*B), B->kind == Dx12ResourceKind::Buffer ? B->buf.size : 0, dstOffset,
						rec->debugName, Dx12OpenLabel(*rec));
				return;
			}
			Dx12NoteCommand(rec, "ResolveQueryData(first, count, dstOffset)", firstQuery, queryCount, dstOffset);
			rec->cl->ResolveQueryData(P->heap.Get(), type, firstQuery, queryCount, B->res.Get(), B->BufferOffset() + dstOffset);
		}

		static void cl_resetQueries(CommandList* /*cl*/, QueryPoolHandle /*pool*/, uint32_t /*first*/, uint32_t /*count*/) noexcept {
			// D3D12 does not require resets; Vulkan impl will fill this.
		}

		static void cl_pushConstants(CommandList* c, ShaderStage stages,
			uint32_t set, uint32_t binding,
			uint32_t dstOffset32, uint32_t num32,
			const void* data) noexcept
		{
			auto* impl = dx12_detail::CL(c);
			if (!impl || !impl->boundLayoutPtr || !data || num32 == 0) {
				BreakIfDebugging();
				return;
			}

			// Find the matching push-constant root param
			const Dx12PipelineLayout* L = impl->boundLayoutPtr;
			const Dx12PipelineLayout::RootConstParam* rc = nullptr;
			for (const auto& r : L->rcParams) { // TODO: Better lookup than linear scan
				if (r.set == set && r.binding == binding) { rc = &r; break; }
			}
			if (!rc) {
				BreakIfDebugging();
				return; // not declared in layout
			}
			// Clamp for safety
			const uint32_t maxAvail = rc->num32;
			if (dstOffset32 >= maxAvail) return;
			if (dstOffset32 + num32 > maxAvail) num32 = maxAvail - dstOffset32;

			// Write to requested stages. On DX12, graphics/compute have distinct root constant slots, and raytracing shaders read the compute ones.
			const auto* p32 = static_cast<const uint32_t*>(data);
			Dx12TapPush(impl, dstOffset32, p32, num32);
			// The words of a range declared as heap indices (ResourceDescriptorHeap[i]) are noted as slots. Other ranges mix indices with
			// byte offsets and counts, which would be taken for slots.
			if (rc->descriptorIndices)
				Dx12TapRootSlots(impl, p32, num32);
			if (rc->descriptorIndices && impl->csuHeapCpuStart.ptr && Dx12KeptNotes())
				for (uint32_t w = 0; w < num32; ++w)
					if (p32[w] < impl->csuHeapCapacity && p32[w] > 0)
						Dx12KeptBakeSlot(impl, impl->csuHeapCpuStart.ptr + SIZE_T(p32[w]) * impl->csuHeapIncrement, p32[w], "root constant");
			if (rc->type == PushConstantRangeType::RootConstants32) {
				const bool compute = static_cast<uint32_t>(stages) & (static_cast<uint32_t>(ShaderStage::Compute) | static_cast<uint32_t>(ShaderStage::AllRayTracing));
				const bool graphics = static_cast<uint32_t>(stages) & static_cast<uint32_t>(ShaderStage::AllGraphics);
				if (compute) {
					impl->cl->SetComputeRoot32BitConstants(rc->rootIndex, num32, p32, dstOffset32);
				}
				if (graphics) {
					impl->cl->SetGraphicsRoot32BitConstants(rc->rootIndex, num32, p32, dstOffset32);
				}
				// Kept for an ExecuteIndirect that sets root constants (cl_executeIndirect sets them again after it).
				auto found = std::find_if(impl->rootConstantValues.begin(), impl->rootConstantValues.end(),
					[&](const auto& entry) { return entry.rootIndex == rc->rootIndex; });
				if (found == impl->rootConstantValues.end()) {
					found = impl->rootConstantValues.insert(impl->rootConstantValues.end(), Dx12CommandList::RootConstantValues{ rc->rootIndex });
				}
				if (found->values.size() < maxAvail) {
					found->values.resize(maxAvail, 0u);
				}
				std::memcpy(found->values.data() + dstOffset32, p32, static_cast<size_t>(num32) * sizeof(uint32_t));
				found->written |= (num32 >= 64 ? ~0ull : ((1ull << num32) - 1ull)) << dstOffset32;
				found->graphics = found->graphics || graphics;
				found->compute = found->compute || compute;
				Dx12SetPushIndexTables(impl, rc->rootIndex, dstOffset32, num32);
				Dx12SetPushAddressBuffers(impl, rc->rootIndex, dstOffset32, num32);
				return;
			}

			auto* shadowState = Dx12GetRootCbvShadowState(impl, *rc);
			if (!shadowState || shadowState->values.size() != maxAvail) {
				BreakIfDebugging();
				return;
			}
			std::memcpy(shadowState->values.data() + dstOffset32, p32, static_cast<size_t>(num32) * sizeof(uint32_t));

			D3D12_GPU_VIRTUAL_ADDRESS gpuAddress = 0;
			void* cpuAddress = nullptr;
			const size_t uploadBytes = static_cast<size_t>(maxAvail) * sizeof(uint32_t);
			if (!Dx12AllocateRootCbvScratch(impl, uploadBytes, gpuAddress, cpuAddress) || !cpuAddress) {
				BreakIfDebugging();
				spdlog::error(
					"DX12 root CBV scratch allocation failed for set={}, binding={}, bytes={}",
					rc->set,
					rc->binding,
					uploadBytes);
				return;
			}
			std::memcpy(cpuAddress, shadowState->values.data(), uploadBytes);

			if (static_cast<uint32_t>(stages) & (static_cast<uint32_t>(ShaderStage::Compute) | static_cast<uint32_t>(ShaderStage::AllRayTracing))) {
				impl->cl->SetComputeRootConstantBufferView(rc->rootIndex, gpuAddress);
			}
			if (static_cast<uint32_t>(stages) & static_cast<uint32_t>(ShaderStage::AllGraphics)) {
				impl->cl->SetGraphicsRootConstantBufferView(rc->rootIndex, gpuAddress);
			}
		}

		static void cl_setPrimitiveTopology(CommandList* cl, PrimitiveTopology pt) noexcept {
			auto* l = dx12_detail::CL(cl);
			if (!l) {
				BreakIfDebugging();
				return;
			}
			l->cl->IASetPrimitiveTopology(ToDX(pt));
			l->topology = pt;
		}

		static void cl_dispatchMesh(CommandList* cl, uint32_t x, uint32_t y, uint32_t z) noexcept {
			auto* l = dx12_detail::CL(cl);
			if (!l) {
				BreakIfDebugging();
				return;
			}
			l->cl->DispatchMesh(x, y, z);
		}

		static void cl_setWorkGraph(CommandList* cl, const WorkGraphHandle& h, const ResourceHandle& backingMemory, bool resetBackingMemory) noexcept {
			if (DxRejectInBundle(cl, "a work graph")) {
				return;
			}
			auto* l = dx12_detail::CL(cl);
			if (!l) {
				BreakIfDebugging();
				return;
			}
			auto wg = l->dev->workGraphs.get(h);
			auto backingMem = l->dev->resources.get(backingMemory);
			if (!wg || !wg->stateObject || !backingMem || !backingMem->res) {
				BreakIfDebugging();
				return;
			}

			D3D12_SET_PROGRAM_DESC desc{};
			desc.Type = D3D12_PROGRAM_TYPE_WORK_GRAPH;
			desc.WorkGraph.Flags = resetBackingMemory ? static_cast<D3D12_SET_WORK_GRAPH_FLAGS>(D3D12_SET_WORK_GRAPH_FLAG_INITIALIZE) : static_cast<D3D12_SET_WORK_GRAPH_FLAGS>(D3D12_WORK_GRAPH_FLAG_NONE);
			desc.WorkGraph.NodeLocalRootArgumentsTable = D3D12_GPU_VIRTUAL_ADDRESS_RANGE_AND_STRIDE(0); // TODO?
			desc.WorkGraph.ProgramIdentifier = wg->programIdentifier;
			D3D12_GPU_VIRTUAL_ADDRESS_RANGE bgMemRange{};
			bgMemRange.StartAddress = backingMem->BufferAddress();
			bgMemRange.SizeInBytes = wg->memoryRequirements.MaxSizeInBytes;
			desc.WorkGraph.BackingMemory = bgMemRange;
			l->cl->SetProgram(&desc);
		}

		static void cl_dispatchWorkGraph(CommandList* cl, const WorkGraphDispatchDesc& desc) noexcept {
			if (DxRejectInBundle(cl, "a work graph")) {
				return;
			}
			auto* l = dx12_detail::CL(cl);
			if (!l) {
				BreakIfDebugging();
				return;
			}

			D3D12_DISPATCH_GRAPH_DESC d{};
			d.Mode = ToDX(desc.dispatchMode);
			switch (desc.dispatchMode) {
			case WorkGraphDispatchMode::NodeCpuInput: {
				d.NodeCPUInput = ToDX(desc.nodeCpuInput);
				l->cl->DispatchGraph(&d);
				return;
			} break;
			case WorkGraphDispatchMode::NodeGpuInput: {
				const auto* input = l->dev->resources.get(desc.nodeGpuInput.inputBuffer);
				if (!input || !input->res) {
					BreakIfDebugging();
					return;
				}
				d.NodeGPUInput = input->BufferAddress() + desc.nodeGpuInput.inputAddressOffset;
				l->cl->DispatchGraph(&d);
				return;
			} break;
			case WorkGraphDispatchMode::MultiNodeCpuInput: {
				D3D12_MULTI_NODE_CPU_INPUT mni{};
				std::vector<D3D12_NODE_CPU_INPUT> mxNodes;
				mni = ToDX(desc.multiNodeCpuInput, mxNodes);
				d.MultiNodeCPUInput = mni;
				l->cl->DispatchGraph(&d);
				return;
			} break;
			case WorkGraphDispatchMode::MultiNodeGpuInput: {
				const auto* input = l->dev->resources.get(desc.multiNodeGpuInput.inputBuffer);
				if (!input || !input->res) {
					BreakIfDebugging();
					return;
				}
				d.MultiNodeGPUInput = input->BufferAddress() + desc.multiNodeGpuInput.inputAddressOffset;
				l->cl->DispatchGraph(&d);
			} break;
			default:
				BreakIfDebugging();
				break;
			}
		}

		// ---------------- Swapchain vtable funcs ----------------
		static uint32_t sc_count(Swapchain* sc) noexcept { return dx12_detail::SC(sc)->count; }
		static uint32_t sc_curr(Swapchain* sc) noexcept { return dx12_detail::SC(sc)->pSlProxySC->GetCurrentBackBufferIndex(); }
		//static ViewHandle sc_rtv(Swapchain* sc, uint32_t i) noexcept { return dx12_detail::SC(sc)->rtvHandles[i]; }
		static ResourceHandle sc_img(Swapchain* sc, uint32_t i) noexcept { return dx12_detail::SC(sc)->imageHandles[i]; }
		// Every 300 presents: what BasicRHI holds by site and memory kind (count and bytes), and DXGI's local and non-local usage
		// against their budgets, so a growth or a budget overrun shows before a device removal.
		static void Dx12LogLiveMemory(Dx12Device* impl) noexcept {
			try {
				static const char* const names[] = { "root-constant pages", "preprocess pages", "descriptor heaps", "buffers", "textures", "heaps", "imports", "other" };
				static const char* const kinds[] = { "device-local", "ReBAR", "system" };
				static_assert(std::size(names) == kLiveSites && std::size(kinds) == kLiveKinds);
				std::string text;
				for (uint32_t kind = 0; kind < kLiveKinds; ++kind) {
					std::string part;
					uint64_t total = 0;
					for (uint32_t site = 0; site < kLiveSites; ++site) {
						const uint64_t n = g_dx12LiveCount[site][kind].load(std::memory_order_relaxed);
						const uint64_t b = g_dx12LiveBytes[site][kind].load(std::memory_order_relaxed);
						total += b;
						if (n) part += std::format("{}{} {} ({:.1f} MiB)", part.empty() ? "" : ", ", names[site], n, b / 1048576.0);
					}
					if (!part.empty()) text += std::format("; {} {:.1f} MiB: {}", kinds[kind], total / 1048576.0, part);
				}
				std::string dxgi;
				ComPtr<IDXGIAdapter3> a3;
				if (impl && impl->adapter && SUCCEEDED(impl->adapter.As(&a3)) && a3) {
					DXGI_QUERY_VIDEO_MEMORY_INFO local{}, nonLocal{};
					if (SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) &&
						SUCCEEDED(a3->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &nonLocal)))
						dxgi = std::format("; DXGI local {:.0f} of {:.0f} MiB, non-local {:.0f} of {:.0f} MiB", local.CurrentUsage / 1048576.0,
							local.Budget / 1048576.0, nonLocal.CurrentUsage / 1048576.0, nonLocal.Budget / 1048576.0);
				}
				spdlog::info("BasicRHI D3D12: live memory{}{}", text, dxgi);
			} catch (...) {
			}
		}

		static Result sc_present(Swapchain* sc, bool vsync, const PresentSyncDesc* presentSync) noexcept {
			auto* s = dx12_detail::SC(sc);
			// The present goes out on the graphics queue the swapchain was made on. A frame finished on another queue is
			// waited for there, on the GPU.
			if (presentSync && presentSync->queue && presentSync->wait.value != 0 && !HandleEqual<QueueHandle>{}(presentSync->queue.GetQueueHandle(), s->dev->gfxHandle)) {
				auto* gfxState = s->dev->queues.get(s->dev->gfxHandle);
				auto* timeline = s->dev->timelines.get(presentSync->wait.t);
				if (!gfxState || !timeline || !timeline->fence) {
					RHI_FAIL(Result::InvalidArgument);
				}
				if (FAILED(gfxState->pNativeQueue->Wait(timeline->fence.Get(), presentSync->wait.value))) {
					RHI_FAIL(Result::Failed);
				}
			}
			UINT syncInterval = vsync ? 1 : 0; UINT flags = 0;
			// Tearing needs the swapchain flag, vsync off, and no exclusive fullscreen.
			if (!vsync && (s->flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)) {
				BOOL fullscreen = FALSE;
				if (FAILED(s->pSlProxySC->GetFullscreenState(&fullscreen, nullptr)) || !fullscreen) {
					flags |= DXGI_PRESENT_ALLOW_TEARING;
				}
			}
			const UINT64 infoQueueStart = Dx12GetInfoQueueMessageCount(s->dev->pNativeDevice.Get());
			const HRESULT hr = s->pSlProxySC->Present(syncInterval, flags);
			Dx12LogInfoQueueMessagesSince(s->dev->pNativeDevice.Get(), infoQueueStart, 64);
			if (SUCCEEDED(hr)) {
				++s->presentCount;
				if (s->presentCount % 300 == 0)
					Dx12LogLiveMemory(s->dev);
			}
			if (FAILED(hr)) {
				const uint64_t waitValue = presentSync ? presentSync->wait.value : 0;
				const auto queueKind = presentSync ? presentSync->queue.GetKind() : QueueKind::Graphics;
				spdlog::critical(
					"DX12 Present failed: hr=0x{:08X} deviceReason=0x{:08X} syncInterval={} "
					"dependencyQueueKind={} dependencyTimeline(index={}, gen={}) dependencyValue={}",
					static_cast<unsigned>(hr),
					static_cast<unsigned>(s->dev->pNativeDevice->GetDeviceRemovedReason()),
					syncInterval,
					static_cast<unsigned>(queueKind),
					presentSync ? presentSync->wait.t.index : 0,
					presentSync ? presentSync->wait.t.generation : 0,
					waitValue);
				LogDredData();
				return ToRHI(hr);
			}
			return hr == DXGI_STATUS_OCCLUDED ? Result::PresentOccluded : Result::Ok;
		}

		static Result sc_imageStatus(Swapchain*) noexcept { return Result::Ok; }

		// waitForDevice: ResizeBuffers' wait for every queue. Without it (resizeBuffersAfterFrames) the caller has waited for the
		// frames that used the images: their copies and presents ran on the queue the swapchain presents on, and DXGI needs only
		// that and no reference to them held. Work on the other queues (compute, copies, uploads) never touches a backbuffer.
		static Result Dx12ResizeSwapchainBuffers(
			Swapchain* sc,
			uint32_t numBuffers,
			uint32_t w, uint32_t h,
			Format newFormat,
			uint32_t flags,
			bool waitForDevice) noexcept
		{
			auto* s = dx12_detail::SC(sc);
			if (!s || !s->pSlProxySC || !s->dev) {
				spdlog::critical(
					"DX12 resizeBuffers: invalid state sc={} proxySc={} dev={}",
					static_cast<void*>(s),
					s ? static_cast<void*>(s->pSlProxySC.Get()) : nullptr,
					s ? static_cast<void*>(s->dev) : nullptr);
				return Result::InvalidNativePointer;
			}

			auto* dev = s->dev;

			const uint32_t oldCount = s->count;
			const uint32_t newCount = (numBuffers != 0) ? numBuffers : oldCount;
			const DXGI_FORMAT newFmt = (newFormat != Format::Unknown) ? ToDxgi(newFormat) : s->fmt;
			const UINT resizeFlags = s->flags | static_cast<UINT>(flags);

			// Ensure nothing is using the old backbuffers.
			if (waitForDevice) Dx12WaitDeviceIdle(dev);

			// Release all refs to old backbuffers.
			Dx12ForgetCapturedImages(dev, *s);
			for (uint32_t i = 0; i < oldCount; ++i)
			{
				if (i < s->images.size())
					s->images[i].Reset();

				if (i < s->imageHandles.size())
				{
					const auto hnd = s->imageHandles[i];
					if (hnd.generation != 0)
						if (auto* r = dev->resources.get(hnd))
							r->res.Reset();
				}
			}

			// Resize swapchain buffers.
			HRESULT hr = s->pSlProxySC->ResizeBuffers((UINT)newCount, (UINT)w, (UINT)h, newFmt, resizeFlags);
			if (FAILED(hr)) {
				spdlog::critical(
					"DX12 resizeBuffers: proxy ResizeBuffers failed hr=0x{:08X} proxySc={} nativeSc={} oldCount={} newCount={} size={}x{} fmt={} flags=0x{:08X} storedFlags=0x{:08X}",
					static_cast<unsigned>(hr),
					static_cast<void*>(s->pSlProxySC.Get()),
					static_cast<void*>(s->pNativeSC.Get()),
					oldCount,
					newCount,
					w,
					h,
					static_cast<unsigned>(newFmt),
					resizeFlags,
					s->flags);
				return ToRHI(hr);
			}

			ComPtr<IDXGISwapChain3> nativeSc3;
		#if BASICRHI_ENABLE_STREAMLINE
			if (s->dev->steamlineInitialized) {
				IDXGISwapChain3* nativeSc3Raw = nullptr;
				g_dx12Streamline.getNativeInterface(s->pSlProxySC.Get(), reinterpret_cast<void**>(&nativeSc3Raw));
				nativeSc3.Attach(nativeSc3Raw);
			}
			else {
		#else
			{
		#endif
				nativeSc3 = s->pSlProxySC;
			}
			if (!nativeSc3) {
				spdlog::critical(
					"DX12 resizeBuffers: slGetNativeInterface returned null native swapchain proxySc={}",
					static_cast<void*>(s->pSlProxySC.Get()));
				return Result::InvalidNativePointer;
			}
			s->pNativeSC = nativeSc3;

			// If w/h were 0, query actual post-resize dims.
			if (w == 0 || h == 0)
			{
				DXGI_SWAP_CHAIN_DESC1 d{};
				if (SUCCEEDED(s->pSlProxySC->GetDesc1(&d))) { s->w = d.Width; s->h = d.Height; }
			}
			else { s->w = (UINT)w; s->h = (UINT)h; }

			s->fmt = newFmt;
			s->count = (UINT)newCount;
			s->flags = resizeFlags;
			if (newFormat != Format::Unknown && s->colorSpace == SwapchainColorSpace::SrgbNonlinear) s->sdrFormat = newFormat;

			// Adjust handle arrays (free excess if shrinking, alloc new if growing).
			if (newCount < s->imageHandles.size())
			{
				for (uint32_t i = newCount; i < (uint32_t)s->imageHandles.size(); ++i)
				{
					const auto hnd = s->imageHandles[i];
					if (hnd.generation != 0)
					{
						if (auto* r = dev->resources.get(hnd))
							r->res.Reset();
						dev->resources.free(hnd);
					}
				}
				s->imageHandles.resize(newCount);
			}
			else
			{
				s->imageHandles.resize(newCount); // default init new entries
			}

			s->images.resize(newCount);

			// A presentation layer replaces its images and its waitable object when it resizes.
			if (s->presentationLayer) {
				if (ComPtr<IDXGISwapChain2> sc2; SUCCEEDED(s->pSlProxySC.As(&sc2))) {
					const HANDLE waitable = sc2->GetFrameLatencyWaitableObject();
					if (s->frameLatencyWaitable && s->frameLatencyWaitable != waitable) CloseHandle(s->frameLatencyWaitable);
					s->frameLatencyWaitable = waitable;
				}
			}
			IDXGISwapChain3* const imageSource = s->presentationLayer ? s->pSlProxySC.Get() : s->pNativeSC.Get();

			// Reacquire and re-register/update resources.
			for (uint32_t i = 0; i < newCount; ++i)
			{
				ComPtr<ID3D12Resource> img;
				hr = imageSource->GetBuffer((UINT)i, IID_PPV_ARGS(&img));
				if (FAILED(hr)) {
					spdlog::critical(
						"DX12 resizeBuffers: GetBuffer failed index={} hr=0x{:08X} nativeSc={}",
						i,
						static_cast<unsigned>(hr),
						static_cast<void*>(s->pNativeSC.Get()));
					return ToRHI(hr);
				}

				s->images[i] = img;

				Dx12Resource t(img, newFmt, s->w, s->h, 1, 1, D3D12_RESOURCE_DIMENSION_TEXTURE2D, 1, s->dev);

				// Preserve existing handle if possible, in case they're being stored externally
				// otherwise allocate a new one.
				if (s->imageHandles[i].generation != 0)
				{
					if (auto* r = dev->resources.get(s->imageHandles[i]))
					{
						r->res = img;
						r->kind = Dx12ResourceKind::Texture;
						r->fmt = newFmt;
						r->tex.w = s->w;
						r->tex.h = s->h;
						r->tex.mips = 1;
						r->tex.arraySize = 1;
						r->tex.depth = 1;
						r->dim = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
						r->dev = s->dev;
					}
					else
						s->imageHandles[i] = dev->resources.alloc(t);
				}
				else
				{
					s->imageHandles[i] = dev->resources.alloc(t);
				}
				DxNoteSwapchainImage(s->imageHandles[i], newFmt, s->w, s->h);
			}

			s->current = s->pSlProxySC->GetCurrentBackBufferIndex();
			return Result::Ok;
		}
		static Result sc_resizeBuffers(Swapchain* sc, uint32_t numBuffers, uint32_t w, uint32_t h, Format newFormat, uint32_t flags) noexcept {
			return Dx12ResizeSwapchainBuffers(sc, numBuffers, w, h, newFormat, flags, true);
		}
		static Result sc_resizeBuffersAfterFrames(Swapchain* sc, uint32_t numBuffers, uint32_t w, uint32_t h, Format newFormat, uint32_t flags) noexcept {
			return Dx12ResizeSwapchainBuffers(sc, numBuffers, w, h, newFormat, flags, false);
		}
		static void sc_setName(Swapchain* sc, const char* n) noexcept {} // Cannot name IDXGISwapChain

		static DXGI_COLOR_SPACE_TYPE Dx12ColorSpace(SwapchainColorSpace colorSpace) noexcept {
			switch (colorSpace) {
			case SwapchainColorSpace::Hdr10St2084: return DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
			case SwapchainColorSpace::ScRgbLinear: return DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709;
			case SwapchainColorSpace::SrgbNonlinear: break;
			}
			return DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
		}

		static void Dx12ApplyHdrMetadata(Dx12Swapchain& s) noexcept {
			ComPtr<IDXGISwapChain4> sc4;
			if (FAILED(s.pSlProxySC.As(&sc4))) return;
			if (!s.hasHdrMetadata || s.colorSpace == SwapchainColorSpace::SrgbNonlinear) {
				sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_NONE, 0, nullptr);
				return;
			}
			// DXGI units: chromaticity in 0.00002 steps, minimum mastering luminance in 0.0001 nits, the rest in nits.
			auto xy = [](float value) { return static_cast<UINT16>(std::clamp(value, 0.0f, 1.0f) * 50000.0f + 0.5f); };
			auto nits = [](float value) { return static_cast<UINT16>(std::clamp(value, 0.0f, 65535.0f) + 0.5f); };
			const HdrMetadata& m = s.hdrMetadata;
			DXGI_HDR_METADATA_HDR10 metadata{};
			metadata.RedPrimary[0] = xy(m.redPrimary[0]);
			metadata.RedPrimary[1] = xy(m.redPrimary[1]);
			metadata.GreenPrimary[0] = xy(m.greenPrimary[0]);
			metadata.GreenPrimary[1] = xy(m.greenPrimary[1]);
			metadata.BluePrimary[0] = xy(m.bluePrimary[0]);
			metadata.BluePrimary[1] = xy(m.bluePrimary[1]);
			metadata.WhitePoint[0] = xy(m.whitePoint[0]);
			metadata.WhitePoint[1] = xy(m.whitePoint[1]);
			metadata.MaxMasteringLuminance = static_cast<UINT>((std::max)(m.maxLuminance, 0.0f) + 0.5f);
			metadata.MinMasteringLuminance = static_cast<UINT>((std::max)(m.minLuminance, 0.0f) * 10000.0f + 0.5f);
			metadata.MaxContentLightLevel = nits(m.maxContentLightLevel);
			metadata.MaxFrameAverageLightLevel = nits(m.maxFrameAverageLightLevel);
			sc4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10, sizeof(metadata), &metadata);
		}

		static SwapchainCaps sc_caps(Swapchain* sc) noexcept {
			auto* s = dx12_detail::SC(sc);
			if (!s) return {};
			SwapchainCaps caps{};
			caps.tearing = (s->flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0;
			caps.presentModeSwitch = true;
			caps.presentWait = false;
			ComPtr<IDXGISwapChain4> sc4;
			caps.hdrMetadata = SUCCEEDED(s->pSlProxySC.As(&sc4));
			caps.presentationLayer = s->presentationLayer;
			caps.presentMode = "flip";
			return caps;
		}

		// Whether the monitor that holds the window is in HDR mode now (Windows HDR on). A factory keeps the outputs as they were when it
		// was made, and a swapchain's GetContainingOutput answers from its factory, so a change since then needs a new factory.
		static bool Dx12WindowOutputIsHdr10(HWND window) noexcept {
			const HMONITOR monitor = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
			ComPtr<IDXGIFactory1> factory;
			if (!monitor || FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)))) return false;
			ComPtr<IDXGIAdapter1> adapter;
			for (UINT a = 0; SUCCEEDED(factory->EnumAdapters1(a, adapter.ReleaseAndGetAddressOf())); ++a) {
				ComPtr<IDXGIOutput> output;
				for (UINT o = 0; SUCCEEDED(adapter->EnumOutputs(o, output.ReleaseAndGetAddressOf())); ++o) {
					ComPtr<IDXGIOutput6> output6;
					DXGI_OUTPUT_DESC1 desc{};
					if (SUCCEEDED(output.As(&output6)) && SUCCEEDED(output6->GetDesc1(&desc)) && desc.Monitor == monitor)
						return desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
				}
			}
			return false;
		}

		static bool sc_isColorSpaceSupported(Swapchain* sc, SwapchainColorSpace colorSpace) noexcept {
			auto* s = dx12_detail::SC(sc);
			if (!s) return false;
			if (colorSpace != SwapchainColorSpace::SrgbNonlinear) {
				// HDR needs the output itself in HDR mode, not only a swapchain that accepts the colour space.
				HWND window = nullptr;
				if (FAILED(s->pSlProxySC->GetHwnd(&window)) || !Dx12WindowOutputIsHdr10(window)) return false;
			}
			UINT support = 0;
			return SUCCEEDED(s->pSlProxySC->CheckColorSpaceSupport(Dx12ColorSpace(colorSpace), &support)) &&
				(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0;
		}

		static Result sc_setColorSpace(Swapchain* sc, SwapchainColorSpace colorSpace) noexcept {
			auto* s = dx12_detail::SC(sc);
			if (!s) {
				RHI_FAIL(Result::InvalidArgument);
			}
			if (colorSpace == s->colorSpace) return Result::Ok;
			if (!sc_isColorSpaceSupported(sc, colorSpace)) return Result::Unsupported;
			const Format sdrFormat = s->sdrFormat;
			const Format format = colorSpace == SwapchainColorSpace::Hdr10St2084 ? Format::R10G10B10A2_UNorm
				: colorSpace == SwapchainColorSpace::ScRgbLinear ? Format::R16G16B16A16_Float
				: sdrFormat;
			if (const Result resizeResult = sc_resizeBuffers(sc, 0, s->w, s->h, format, 0); resizeResult != Result::Ok) {
				return resizeResult;
			}
			s->sdrFormat = sdrFormat;  // resizing to an HDR format does not change the SDR one
			if (const HRESULT hr = s->pSlProxySC->SetColorSpace1(Dx12ColorSpace(colorSpace)); FAILED(hr)) {
				return ToRHI(hr);
			}
			s->colorSpace = colorSpace;
			Dx12ApplyHdrMetadata(*s);
			return Result::Ok;
		}

		static SwapchainColorSpace sc_colorSpace(Swapchain* sc) noexcept {
			auto* s = dx12_detail::SC(sc);
			return s ? s->colorSpace : SwapchainColorSpace::SrgbNonlinear;
		}

		static Result sc_setHdrMetadata(Swapchain* sc, const HdrMetadata& metadata) noexcept {
			auto* s = dx12_detail::SC(sc);
			if (!s) {
				RHI_FAIL(Result::InvalidArgument);
			}
			ComPtr<IDXGISwapChain4> sc4;
			if (FAILED(s->pSlProxySC.As(&sc4))) return Result::Unsupported;
			s->hdrMetadata = metadata;
			s->hasHdrMetadata = true;
			// Sent now in HDR; an SDR swapchain sends it when it switches.
			if (s->colorSpace != SwapchainColorSpace::SrgbNonlinear) Dx12ApplyHdrMetadata(*s);
			return Result::Ok;
		}

		static Result sc_setMaximumFrameLatency(Swapchain* sc, uint32_t frames) noexcept {
			auto* s = dx12_detail::SC(sc);
			if (!s || frames == 0) {
				RHI_FAIL(Result::InvalidArgument);
			}
			ComPtr<IDXGISwapChain2> sc2;
			if (FAILED(s->pSlProxySC.As(&sc2))) return Result::Unsupported;
			return ToRHI(sc2->SetMaximumFrameLatency(frames));
		}

		static Result sc_waitForFrameLatency(Swapchain* sc, uint64_t timeoutNs) noexcept {
			auto* s = dx12_detail::SC(sc);
			if (!s) {
				RHI_FAIL(Result::InvalidArgument);
			}
			if (!s->frameLatencyWaitable) return Result::Unsupported;
			const DWORD timeoutMs = timeoutNs == UINT64_MAX ? INFINITE
				: static_cast<DWORD>((std::min)((timeoutNs + 999'999ull) / 1'000'000ull, static_cast<uint64_t>(INFINITE - 1)));
			const DWORD waitResult = WaitForSingleObjectEx(s->frameLatencyWaitable, timeoutMs, TRUE);
			if (waitResult == WAIT_OBJECT_0) return Result::Ok;
			if (waitResult == WAIT_TIMEOUT) return Result::WaitTimeout;
			return Result::Failed;
		}

		static void* sc_frameLatencyWaitableObject(Swapchain* sc) noexcept {
			auto* s = dx12_detail::SC(sc);
			return s ? s->frameLatencyWaitable : nullptr;
		}

		static uint64_t sc_presentCount(Swapchain* sc) noexcept {
			auto* s = dx12_detail::SC(sc);
			return s ? s->presentCount : 0;
		}

		static Result sc_waitForPresent(Swapchain*, uint64_t, uint64_t) noexcept {
			return Result::Unsupported;
		}

		// DXGI orders the back buffer on the swapchain's queue: there is no acquire to wait on.
		static TimelinePoint sc_acquirePoint(Swapchain*) noexcept {
			return {};
		}

		static Format sc_format(Swapchain* sc) noexcept {
			auto* s = dx12_detail::SC(sc);
			if (!s) return Format::Unknown;
			// DXGI makes the format asked for; the HDR colour spaces fix their own (as sc_setColorSpace does).
			return s->colorSpace == SwapchainColorSpace::Hdr10St2084 ? Format::R10G10B10A2_UNorm
				: s->colorSpace == SwapchainColorSpace::ScRgbLinear ? Format::R16G16B16A16_Float
				: s->sdrFormat;
		}
		static void sc_extent(Swapchain* sc, uint32_t* width, uint32_t* height) noexcept {
			auto* s = dx12_detail::SC(sc);
			if (width) *width = s ? s->w : 0;
			if (height) *height = s ? s->h : 0;
		}
		// ---------------- Resource vtable funcs ----------------

		static void buf_map(Resource* r, void** data, uint64_t offset, uint64_t size) noexcept {
			if (!r || !data) {
				BreakIfDebugging();
				return;
			}
			auto* B = dx12_detail::Res(r);
			if (!B || !B->res) {
				*data = nullptr;
				BreakIfDebugging();
				return;
			}

			// A packed buffer in a host-visible heap is its start in the heap's lasting mapping (Dx12HeapSpanBuffer).
			const uint64_t base = B->BufferOffset();
			if (B->packed && B->span && B->span->mapped) {
				*data = B->span->mapped + size_t(base + offset);
				return;
			}
			D3D12_RANGE readRange{};
			D3D12_RANGE* pRange = nullptr;
			if (size != ~0ull) {
				readRange.Begin = SIZE_T(base + offset);
				readRange.End = SIZE_T(base + offset + size);
				pRange = &readRange;
			} else if (B->packed) {
				readRange.Begin = SIZE_T(base);
				readRange.End = SIZE_T(base + B->buf.size);
				pRange = &readRange;
			}

			void* ptr = nullptr;
			HRESULT hr = B->res->Map(0, pRange, &ptr);
			if (SUCCEEDED(hr)) {
				*data = static_cast<uint8_t*>(ptr) + size_t(base + offset);
			}
			else {
				*data = nullptr;
			}
		}

		static void buf_unmap(Resource* r, uint64_t writeOffset, uint64_t writeSize) noexcept {
			auto* B = dx12_detail::Res(r);
			if (!B || !B->res) {
				BreakIfDebugging();
				return;
			}
			// A packed buffer's heap stays mapped: nothing to unmap.
			if (B->packed && B->span && B->span->mapped)
				return;
			const uint64_t base = B->BufferOffset();
			D3D12_RANGE range{};
			if (writeSize != ~0ull) {
				range.Begin = SIZE_T(base + writeOffset);
				range.End = SIZE_T(base + writeOffset + writeSize);
			} else if (B->packed) {
				range.Begin = SIZE_T(base);
				range.End = SIZE_T(base + B->buf.size);
			}
			B->res->Unmap(0, (writeSize != ~0ull || B->packed) ? &range : nullptr);
		}

		static void buf_setName(Resource* r, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* B = dx12_detail::Res(r);
			if (!B || !B->res) {
				BreakIfDebugging();
				return;
			}
			if (B->packed)
				B->name = n;
			else
				B->res->SetName(s2ws(n).c_str());
			Dx12TapRenamed(*B, r->GetHandle(), n);
		}

		static void tex_map(Resource* r, void** data, uint64_t /*offset*/, uint64_t /*size*/) noexcept {
			if (!r || !data) {
				BreakIfDebugging();
				return;
			}
			auto* T = dx12_detail::Res(r);
			if (!T || !T->res) {
				*data = nullptr;
				BreakIfDebugging();
				return;
			}

			// NOTE: Texture mapping is only valid on UPLOAD/READBACK heaps.
			// This returns a pointer to subresource 0 memory. Caller must compute
			// row/slice offsets via GetCopyableFootprints.
			void* ptr = nullptr;
			HRESULT hr = T->res->Map(0, nullptr, &ptr);
			*data = SUCCEEDED(hr) ? ptr : nullptr;
		}
		static void tex_unmap(Resource* r, uint64_t writeOffset, uint64_t writeSize) noexcept {
			auto* T = dx12_detail::Res(r);
			if (T && T->res) T->res->Unmap(0, nullptr);
		}

		static void tex_setName(Resource* r, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* T = dx12_detail::Res(r);
			if (!T || !T->res) {
				BreakIfDebugging();
				return;
			}
			T->res->SetName(s2ws(n).c_str());
			Dx12TapRenamed(*T, r->GetHandle(), n);
		}

		static void as_setName(AccelerationStructure* as, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* A = dx12_detail::AS(as);
			if (!A || !A->dev) {
				BreakIfDebugging();
				return;
			}
			auto* storage = A->dev->resources.get(A->storage);
			if (!storage || !storage->res) {
				BreakIfDebugging();
				return;
			}
			storage->res->SetName(s2ws(n).c_str());
		}

		// ------------------ Allocator vtable funcs ----------------
		// D3D12 has no trim. An allocator's memory is freed by its Reset.
		static void ca_trim(CommandAllocator*) noexcept {}

		static void ca_reset(CommandAllocator* ca) noexcept {
			if (!ca || !ca->impl) {
				BreakIfDebugging();
				return;
			}
			auto* A = dx12_detail::Alloc(ca);
			// D3D12 resets an allocator only while none of its lists records (the RHI does not ask that: Vulkan resets a pool's
			// recording buffers with it). Close any still recording, and forget the lists that are gone.
			if (A->dev) {
				std::erase_if(A->lists, [&](const CommandListHandle& h) {
					auto* list = A->dev->commandLists.get(h);
					if (!list)
						return true;
					Dx12CloseRecording(*list);
					if (uint64_t completed = 0; Dx12ListLifetimeMode() > 0 && Dx12ListPending(*list, completed))
						Dx12ListLifetimeViolation("allocator reset while this list's last submission is pending", *list, completed, -1);
					return false;
				});
			}
			const HRESULT resetResult = A->alloc->Reset();
			if (FAILED(resetResult)) {
				spdlog::error(
					"D3D12 command allocator Reset failed: HRESULT 0x{:08X}",
					static_cast<unsigned>(resetResult));
				BreakIfDebugging();
			}
			if (A->bundleAlloc) {
				if (const HRESULT bundleResult = A->bundleAlloc->Reset(); FAILED(bundleResult)) {
					spdlog::error("D3D12 bundle allocator Reset failed: HRESULT 0x{:08X}", static_cast<unsigned>(bundleResult));
					BreakIfDebugging();
				}
			}
		}

		// A secondary is a bundle: it inherits the executing list's render targets, viewport and scissor, so there is nothing to
		// begin beyond the Reset that opened it. A bundle can hold neither copies nor barriers: a secondary outside rendering is unsupported.
		static Result cl_beginSecondary(CommandList* cl, const SecondaryInheritance& inheritance) noexcept {
			auto* l = dx12_detail::CL(cl);
			if (!l || !l->cl || !l->bundle) {
				RHI_FAIL(Result::InvalidCall);
			}
			if (!inheritance.insideRendering) {
				RHI_FAIL(Result::Unsupported);
			}
			if (l->pendingError != Result::Ok) {
				return l->pendingError;  // Recycle failed
			}
			// The Reset Recycle left for here (or the first one of a bundle made closed): it opens the bundle.
			if (!l->open) {
				ID3D12CommandAllocator* allocator = l->pendingReset ? l->pendingReset.Get() : l->alloc.Get();
				if (const HRESULT hr = l->cl->Reset(allocator, nullptr); FAILED(hr)) {
					spdlog::error("D3D12 bundle Reset failed for '{}': HRESULT 0x{:08X}", l->debugName, static_cast<unsigned>(hr));
					RHI_FAIL(ToRHI(hr));
				}
				l->open = true;
				l->closeFailed = false;
				l->pendingReset.Reset();
				Dx12NoteReset(*l);
				Dx12ResetDiagnostics(*l);
			}
			if (inheritance.debugName) {
				cl_setName(cl, inheritance.debugName);
			}
			return Result::Ok;
		}

		static void cl_executeCommands(CommandList* cl, Span<CommandList* const> lists) noexcept {
			auto* l = dx12_detail::CL(cl);
			if (!l || !l->cl) {
				BreakIfDebugging();
				return;
			}
			if (DxRejectInBundle(cl, "ExecuteCommands")) {
				return;
			}
			for (uint32_t index = 0; index < lists.size; ++index) {
				auto* bundle = lists.data[index] ? dx12_detail::CL(lists.data[index]) : nullptr;
				if (!bundle || !bundle->bundle || !bundle->cl || bundle->pendingError != Result::Ok) {
					spdlog::error("D3D12 ExecuteCommands: list {} of {} is not a valid secondary", index, lists.size);
					BreakIfDebugging();
					return;
				}
				Dx12NoteCommand(l, "ExecuteBundle(index, of, -)", index, lists.size);
				Dx12TapRun(l, bundle);
				l->cl->ExecuteBundle(bundle->cl.Get());
			}
			// A bundle's state changes carry back into this list: set the list's values again before they are read.
			l->stencilRefApplied = false;
			l->topology = PrimitiveTopology::Unknown;
			l->blendFactorApplied = false;
		}

		static void cl_setStencilRef(CommandList* cl, uint32_t reference) noexcept {
			auto* l = dx12_detail::CL(cl);
			if (!l || !l->cl) {
				BreakIfDebugging();
				return;
			}
			l->cl->OMSetStencilRef(reference);
			l->stencilRef = reference;
			l->stencilRefApplied = true;
		}

		static void cl_setViewports(CommandList* cl, Span<const Viewport> viewports) noexcept {
			if (DxRejectInBundle(cl, "SetViewports")) {
				return;
			}
			auto* l = dx12_detail::CL(cl);
			if (!l || !l->cl || viewports.size == 0) {
				BreakIfDebugging();
				return;
			}
			if (viewports.size > MAX_VIEWPORTS) {
				spdlog::error("D3D12 SetViewports: {} viewports, the device takes {}", viewports.size, MAX_VIEWPORTS);
				if (l->pendingError == Result::Ok) l->pendingError = Result::Unsupported;
				BreakIfDebugging();
				return;
			}
			std::array<D3D12_VIEWPORT, MAX_VIEWPORTS> native{};
			for (uint32_t i = 0; i < viewports.size; ++i) {
				const Viewport& v = viewports.data[i];
				native[i] = { v.x, v.y, v.width, v.height, v.minDepth, v.maxDepth };
			}
			l->cl->RSSetViewports(viewports.size, native.data());
		}

		static void cl_setScissors(CommandList* cl, Span<const ScissorRect> scissors) noexcept {
			if (DxRejectInBundle(cl, "SetScissors")) {
				return;
			}
			auto* l = dx12_detail::CL(cl);
			if (!l || !l->cl || scissors.size == 0) {
				BreakIfDebugging();
				return;
			}
			if (scissors.size > MAX_VIEWPORTS) {
				spdlog::error("D3D12 SetScissors: {} scissors, the device takes {}", scissors.size, MAX_VIEWPORTS);
				if (l->pendingError == Result::Ok) l->pendingError = Result::Unsupported;
				BreakIfDebugging();
				return;
			}
			std::array<D3D12_RECT, MAX_VIEWPORTS> native{};
			for (uint32_t i = 0; i < scissors.size; ++i) {
				const ScissorRect& s = scissors.data[i];
				// The right and bottom edges stop at INT32_MAX, as on Vulkan, rather than wrapping.
				native[i] = { static_cast<LONG>(s.x), static_cast<LONG>(s.y),
					static_cast<LONG>((std::min)(static_cast<int64_t>(s.x) + s.width, int64_t{ INT32_MAX })),
					static_cast<LONG>((std::min)(static_cast<int64_t>(s.y) + s.height, int64_t{ INT32_MAX })) };
			}
			l->cl->RSSetScissorRects(scissors.size, native.data());
		}

		static void cl_setBlendFactor(CommandList* cl, const float rgba[4]) noexcept {
			auto* l = dx12_detail::CL(cl);
			if (!l || !l->cl || !rgba) {
				BreakIfDebugging();
				return;
			}
			std::copy(rgba, rgba + 4, l->blendFactor);
			l->cl->OMSetBlendFactor(l->blendFactor);
			l->blendFactorApplied = true;
		}

		// ------------------ QueryPool vtable funcs ----------------
		static QueryResultInfo qp_getQueryResultInfo(QueryPool* p) noexcept {
			auto* P = dx12_detail::QP(p);
			QueryResultInfo out{};
			if (!P) {
				BreakIfDebugging();
				return out;
			}
			out.count = P->count;

			switch (P->type) {
			case D3D12_QUERY_HEAP_TYPE_TIMESTAMP:
				out.type = QueryType::Timestamp;
				out.elementSize = sizeof(uint64_t);
				break;
			case D3D12_QUERY_HEAP_TYPE_OCCLUSION:
				out.type = QueryType::Occlusion;
				out.elementSize = sizeof(uint64_t);
				break;
			case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS:
				out.type = QueryType::PipelineStatistics;
				out.elementSize = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
				break;
			case D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS1:
				out.type = QueryType::PipelineStatistics;
				out.elementSize = sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS1);
				break;
			}
			return out;
		}

		static PipelineStatsLayout qp_getPipelineStatsLayout(QueryPool* p,
			PipelineStatsFieldDesc* outBuf,
			uint32_t cap) noexcept
		{
			auto* P = dx12_detail::QP(p);
			PipelineStatsLayout L{};
			if (!P) {
				BreakIfDebugging();
				return L;
			}

			L.info = qp_getQueryResultInfo(p);

			// Build a local vector, then copy to outBuf
			std::vector<PipelineStatsFieldDesc> tmp;
			tmp.reserve(16);

			if (!P->usePSO1) {
				using S = D3D12_QUERY_DATA_PIPELINE_STATISTICS;
				auto push = [&](PipelineStatTypes f, size_t off) {
					tmp.push_back({ f, uint32_t(off), uint32_t(sizeof(uint64_t)), true });
					};

				for (unsigned int i = 0; i < cap; i++) {
					auto type = outBuf[i].field;
					switch (type) {
					case PipelineStatTypes::IAVertices:            push(type, offsetof(S, IAVertices)); break;
					case PipelineStatTypes::IAPrimitives:          push(type, offsetof(S, IAPrimitives)); break;
					case PipelineStatTypes::VSInvocations:         push(type, offsetof(S, VSInvocations)); break;
					case PipelineStatTypes::GSInvocations:         push(type, offsetof(S, GSInvocations)); break;
					case PipelineStatTypes::GSPrimitives:          push(type, offsetof(S, GSPrimitives)); break;
					case PipelineStatTypes::TSControlInvocations:  push(type, offsetof(S, HSInvocations)); break;
					case PipelineStatTypes::TSEvaluationInvocations: push(type, offsetof(S, DSInvocations)); break;
					case PipelineStatTypes::PSInvocations:         push(type, offsetof(S, PSInvocations)); break;
					case PipelineStatTypes::CSInvocations:         push(type, offsetof(S, CSInvocations)); break;
					case PipelineStatTypes::TaskInvocations:       tmp.push_back({ PipelineStatTypes::TaskInvocations, 0, 0, false }); break;
					case PipelineStatTypes::MeshInvocations:       tmp.push_back({ PipelineStatTypes::MeshInvocations, 0, 0, false }); break;
					case PipelineStatTypes::MeshPrimitives:        tmp.push_back({ PipelineStatTypes::MeshPrimitives,  0, 0, false }); break;
					default:
						tmp.push_back({ type, 0, 0, false });
						break;
					}
				}
			}
			else {
				using S = D3D12_QUERY_DATA_PIPELINE_STATISTICS1;
				auto push = [&](PipelineStatTypes f, size_t off) {
					tmp.push_back({ f, uint32_t(off), uint32_t(sizeof(uint64_t)), true });
					};

				for (unsigned int i = 0; i < cap; i++) {
					auto type = outBuf[i].field;
					switch (type) {
					case PipelineStatTypes::IAVertices:            push(type, offsetof(S, IAVertices)); break;
					case PipelineStatTypes::IAPrimitives:          push(type, offsetof(S, IAPrimitives)); break;
					case PipelineStatTypes::VSInvocations:         push(type, offsetof(S, VSInvocations)); break;
					case PipelineStatTypes::GSInvocations:         push(type, offsetof(S, GSInvocations)); break;
					case PipelineStatTypes::GSPrimitives:          push(type, offsetof(S, GSPrimitives)); break;
					case PipelineStatTypes::TSControlInvocations:  push(type, offsetof(S, HSInvocations)); break;
					case PipelineStatTypes::TSEvaluationInvocations: push(type, offsetof(S, DSInvocations)); break;
					case PipelineStatTypes::PSInvocations:         push(type, offsetof(S, PSInvocations)); break;
					case PipelineStatTypes::CSInvocations:         push(type, offsetof(S, CSInvocations)); break;
					case PipelineStatTypes::TaskInvocations:       push(type, offsetof(S, ASInvocations)); break;
					case PipelineStatTypes::MeshInvocations:       push(type, offsetof(S, MSInvocations)); break;
					case PipelineStatTypes::MeshPrimitives:        push(type, offsetof(S, MSPrimitives)); break;
					default:
						tmp.push_back({ type, 0, 0, false });
						break;
					}
				}
			}

			// Copy out
			const uint32_t n = std::min<uint32_t>(cap, (uint32_t)tmp.size());
			if (outBuf && n) std::memcpy(outBuf, tmp.data(), n * sizeof(tmp[0]));
			// Return layout header: info + fields span (caller knows cap, we return size via .fields.size)
			L.fields = { outBuf, n };
			return L;
		}

		static void qp_setName(QueryPool* qp, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* Q = dx12_detail::QP(qp);
			if (!Q || !Q->heap) {
				BreakIfDebugging();
				return;
			}
			Q->heap->SetName(s2ws(n).c_str());
		}

		// ------------------ Pipeline vtable funcs ----------------
		static void pso_setName(Pipeline* p, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* P = dx12_detail::Pso(p);
			if (!P || (!P->pso && !P->stateObject)) {
				BreakIfDebugging();
				return;
			}
			if (P->stateObject) P->stateObject->SetName(s2ws(n).c_str());
			else P->pso->SetName(s2ws(n).c_str());
		}

		// ------------------ WorkGraph vtable funcs ----------------
		static uint64_t wg_getRequiredScratchMemorySize(WorkGraph* wg) noexcept {
			auto* W = dx12_detail::WG(wg);
			if (!W) {
				BreakIfDebugging();
				return 0;
			}
			return W->memoryRequirements.MaxSizeInBytes;
		}
		static void wg_setName(WorkGraph* wg, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			if (!wg || !wg->IsValid()) {
				BreakIfDebugging();
				return;
			}
			auto* W = dx12_detail::WG(wg);
			if (!W || !W->stateObject) {
				BreakIfDebugging();
				return;
			}
			W->stateObject->SetName(s2ws(n).c_str());
		}

		// ------------------ PipelineLayout vtable funcs ----------------
		static void pl_setName(PipelineLayout* pl, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* L = dx12_detail::PL(pl);
			if (!L || !L->root) {
				BreakIfDebugging();
				return;
			}
			L->root->SetName(s2ws(n).c_str());
		}

		// ------------------ CommandSignature vtable funcs ----------------
		static void cs_setName(CommandSignature* cs, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* S = dx12_detail::CSig(cs);
			if (!S || !S->sig) {
				BreakIfDebugging();
				return;
			}
			S->sig->SetName(s2ws(n).c_str());
		}

		// ------------------ DescriptorHeap vtable funcs ----------------
		static void dh_setName(DescriptorHeap* dh, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* H = dx12_detail::DH(dh);
			if (!H || !H->heap) {
				BreakIfDebugging();
				return;
			}
			H->heap->SetName(s2ws(n).c_str());
		}

		// ------------------ Sampler vtable funcs ----------------
		static void s_setName(Sampler* s, const char* n) noexcept {
			return; // cannot name ID3D12SamplerState
		}

		// ------------------ Timeline vtable funcs ----------------
		static uint64_t tl_timelineCompletedValue(Timeline* t) noexcept {
			auto* impl = dx12_detail::TL(t);
			if (!impl) {
				if (t) {
					spdlog::error(
						"DX12 GetCompletedValue called with a stale timeline handle (index={}, gen={})",
						t->GetHandle().index,
						t->GetHandle().generation);
				}
				else {
					spdlog::error("DX12 GetCompletedValue called with a null timeline");
				}
				BreakIfDebugging();
				return 0;
			}
			const uint64_t value = impl->fence ? impl->fence->GetCompletedValue() : 0;
			if (value == UINT64_MAX) {
				Dx12LogTimelineHistory("GetCompletedValue returned UINT64_MAX", t->GetHandle(), *impl, value);
				LogDredData();
			}
			return value;
		}

		/**
		 * @brief Signals the fence from the CPU. It does not add to recentSignals, so the submitted-signal guard skips a timeline
		 * only the host signals: a GPU wait for a host value may be submitted before it.
		 */
		static Result tl_timelineHostSignal(Timeline* tl, uint64_t value) noexcept {
			auto* TL = dx12_detail::TL(tl);
			if (!TL || !TL->fence) {
				RHI_FAIL(Result::InvalidArgument);
			}
			if (FAILED(TL->fence->Signal(value))) {
				RHI_FAIL(Result::Failed);
			}
			TL->RaiseSubmittedSignal(value);
			return Result::Ok;
		}

		static Result tl_timelineHostWait(Timeline* tl, const uint64_t p, uint32_t timeout_ms) noexcept {
			auto* TL = dx12_detail::TL(tl);
			if (!TL || !TL->fence) {
				RHI_FAIL(Result::InvalidArgument);
			}
			// Held past the wait, during which another thread may destroy the timeline.
			const Microsoft::WRL::ComPtr<ID3D12Fence> fence = TL->fence;
			HANDLE e = CreateEvent(nullptr, FALSE, FALSE, nullptr);
			if (!e) {
				BreakIfDebugging();
				return Result::Failed;
			}
			HRESULT hr = fence->SetEventOnCompletion(p, e);
			if (FAILED(hr)) {
				CloseHandle(e);
				BreakIfDebugging();
				return Result::Failed;
			}
			const DWORD waitMs = (timeout_ms == UINT32_MAX) ? INFINITE : static_cast<DWORD>(timeout_ms);
			DWORD waitResult = WaitForSingleObject(e, waitMs);
			CloseHandle(e);
			if (waitResult == WAIT_TIMEOUT) {
				return Result::WaitTimeout;
			}
			if (waitResult != WAIT_OBJECT_0) {
				RHI_FAIL(Result::Failed);
			}
			// A removed device sets its fences to UINT64_MAX, which ends the wait without the work.
			if (fence->GetCompletedValue() == UINT64_MAX) {
				Microsoft::WRL::ComPtr<ID3D12Device> device;
				if (SUCCEEDED(fence->GetDevice(IID_PPV_ARGS(&device)))) {
					if (const HRESULT removed = device->GetDeviceRemovedReason(); FAILED(removed)) {
						return ToRHI(removed);
					}
				}
			}
			return Result::Ok;
		}
		class Dx12CompletionWait final : public CompletionWait {
			struct Registration {
				ComPtr<ID3D12Fence> fence;
				HANDLE event = nullptr;
				uint64_t value = 0;
			};
		public:
			explicit Dx12CompletionWait(Dx12Device* device) : m_device(device) {
				m_control = CreateEvent(nullptr, TRUE, FALSE, nullptr);
			}
			bool Valid() const noexcept { return m_control != nullptr; }
			~Dx12CompletionWait() override {
				// Event registrations cannot be cancelled. Destruction is a teardown
				// boundary: retain each event until its registered fence has completed.
				for (auto& registration : m_registrations) if (registration.event) {
					if (registration.fence->GetCompletedValue() < registration.value)
						WaitForSingleObject(registration.event, INFINITE);
					CloseHandle(registration.event);
				}
				if (m_control) CloseHandle(m_control);
			}
			uint64_t WakeVersion() const noexcept override { return m_version.load(std::memory_order_acquire); }
			Result Notify() noexcept override {
				std::lock_guard lock(m_mutex);
				m_version.fetch_add(1, std::memory_order_release);
				return SetEvent(m_control) ? Result::Ok : Result::Failed;
			}
			Result Wait(Span<TimelinePoint> points, uint64_t observed) noexcept override {
				if (points.size > MaxTimelines || (points.size && !points.data)) return Result::InvalidArgument;
				std::array<HANDLE, MaxTimelines + 1> events{};
				events[0] = m_control;
				uint32_t eventCount = 1;
				for (const auto& point : points) {
					auto* timeline = m_device->timelines.get(point.t);
					if (!timeline || !timeline->fence || !point.value || point.value == UINT64_MAX) return Result::InvalidArgument;
					const auto completed = timeline->fence->GetCompletedValue();
					if (completed == UINT64_MAX) return Result::Failed;
					if (completed >= point.value) return Result::Ok;
					Registration* entry = nullptr;
					for (auto& candidate : m_registrations)
						if (candidate.fence.Get() == timeline->fence.Get()) { entry = &candidate; break; }
					if (!entry) {
						for (auto& candidate : m_registrations) {
							if (!candidate.fence || candidate.fence->GetCompletedValue() >= candidate.value) {
								if (candidate.event) CloseHandle(candidate.event);
								candidate = {};
								candidate.fence = timeline->fence;
								entry = &candidate;
								break;
							}
						}
					}
					if (!entry) return Result::Failed;
					if (!entry->event || completed >= entry->value) {
						if (!entry->event) entry->event = CreateEvent(nullptr, TRUE, FALSE, nullptr);
						if (!entry->event) return Result::Failed;
						ResetEvent(entry->event);
						const auto result = entry->fence->SetEventOnCompletion(point.value, entry->event);
						if (FAILED(result)) return Result::Failed;
						entry->value = point.value;
					} else if (point.value < entry->value) return Result::InvalidArgument;
					// A previous lower value may wake us first; caller rechecks/rearms.
					events[eventCount++] = entry->event;
				}
				{
					std::lock_guard lock(m_mutex);
					if (observed != m_version.load(std::memory_order_acquire)) return Result::Ok;
					ResetEvent(m_control);
				}
				const auto result = WaitForMultipleObjects(eventCount, events.data(), FALSE, INFINITE);
				return result >= WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + eventCount ? Result::Ok : Result::Failed;
			}
		private:
			Dx12Device* m_device;
			HANDLE m_control = nullptr;
			std::array<Registration, MaxTimelines> m_registrations;
			std::atomic<uint64_t> m_version{0};
			std::mutex m_mutex;
		};
		static Result d_createCompletionWait(Device* device, std::unique_ptr<CompletionWait>& out) noexcept {
			try {
				auto result = std::make_unique<Dx12CompletionWait>(static_cast<Dx12Device*>(device->impl));
				if (!result->Valid()) return Result::Failed;
				out = std::move(result);
				return Result::Ok;
			} catch (...) { return Result::Failed; }
		}

		static void tl_setName(Timeline* tl, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* T = dx12_detail::TL(tl);
			if (!T || !T->fence) {
				BreakIfDebugging();
				return;
			}
			T->debugName = n;
			T->fence->SetName(s2ws(n).c_str());
		}

		// ------------------ Heap vtable funcs ----------------
		static void h_setName(Heap* h, const char* n) noexcept {
			if (!n) {
				BreakIfDebugging();
				return;
			}
			auto* H = dx12_detail::Hp(h);
			if (!H || !H->heap) {
				BreakIfDebugging();
				return;
			}
			H->heap->SetName(s2ws(n).c_str());
		}

		// ---------------- Helpers ----------------

		void EnableShaderBasedValidation() {
			ComPtr<ID3D12Debug> spDebugController0;
			ComPtr<ID3D12Debug1> spDebugController1;
			VERIFY(D3D12GetDebugInterface(IID_PPV_ARGS(&spDebugController0)));
			VERIFY(spDebugController0->QueryInterface(IID_PPV_ARGS(&spDebugController1)));
			spDebugController1->SetEnableGPUBasedValidation(true);
		}

		static void EnableDebug(ID3D12Device* device) {
			ComPtr<ID3D12Debug> debugController;
			if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debugController)))) {
				debugController->EnableDebugLayer();
			}
			//EnableShaderBasedValidation();
			ComPtr<ID3D12InfoQueue> iq; if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&iq)))) {
				D3D12_MESSAGE_ID blocked[] = { (D3D12_MESSAGE_ID)1356, (D3D12_MESSAGE_ID)1328, (D3D12_MESSAGE_ID)1008 };
				D3D12_INFO_QUEUE_FILTER f{}; f.DenyList.NumIDs = (UINT)_countof(blocked); f.DenyList.pIDList = blocked; iq->AddStorageFilterEntries(&f);
				iq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, false);
				iq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, false);
				iq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_WARNING, false);
				spdlog::info("D3D12 debug layer enabled; break-on-severity disabled so InfoQueue messages can be logged.");
			}
			ComPtr<ID3D12InfoQueue1> iq1;
			if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&iq1)))) {
				DWORD callbackCookie = 0;
				if (FAILED(iq1->RegisterMessageCallback(&Dx12DebugMessageCallback,
					D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &callbackCookie))) {
					spdlog::warn("D3D12 debug message callback registration failed");
				}
			}
		}

	#if BASICRHI_ENABLE_STREAMLINE
		void SlLogMessageCallback(sl::LogType level, const char* message) {
			// BASICRHI_STREAMLINE_LOG=1 forwards Streamline's log, verbose (InitSL sets the level).
			static const bool forward = [] { const char* v = std::getenv("BASICRHI_STREAMLINE_LOG"); return v && v[0] == '1'; }();
			if (forward) spdlog::info("Streamline Log [{}]: {}", static_cast<int>(level), message ? message : "");
		}

		// Streamline's resources, and DLSS's through it, are allocated here so they get high residency priority: over the
		// OS budget, video memory otherwise demotes them like anything else, and upscaling from system memory was 14 ms.
		std::atomic<uint64_t> g_slAllocatedBytes{ 0u };
		sl::Resource SlAllocateResource(const sl::ResourceAllocationDesc* desc, void* device) {
			sl::Resource out(desc ? desc->type : sl::ResourceType::eUnknown, nullptr, desc ? desc->state : 0u);
			auto* d3d = static_cast<ID3D12Device*>(device);
			if (!desc || !desc->desc || !d3d || (desc->type != sl::ResourceType::eTex2d && desc->type != sl::ResourceType::eBuffer)) {
				spdlog::error("Streamline asked for an allocation the host can't make (type {})", desc ? static_cast<int>(desc->type) : -1);
				return out;
			}
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_DEFAULT;
			if (desc->heap) heap = *static_cast<const D3D12_HEAP_PROPERTIES*>(desc->heap);
			const auto& resourceDesc = *static_cast<const D3D12_RESOURCE_DESC*>(desc->desc);
			ID3D12Resource* resource = nullptr;
			const HRESULT hr = d3d->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &resourceDesc,
				static_cast<D3D12_RESOURCE_STATES>(desc->state), nullptr, IID_PPV_ARGS(&resource));
			if (FAILED(hr) || !resource) {
				spdlog::error("Streamline allocation failed: {:#x}", static_cast<uint32_t>(hr));
				return out;
			}
			if (heap.Type == D3D12_HEAP_TYPE_DEFAULT) {
				Microsoft::WRL::ComPtr<ID3D12Device1> device1;
				if (SUCCEEDED(d3d->QueryInterface(IID_PPV_ARGS(&device1)))) {
					ID3D12Pageable* pageable = resource;
					const D3D12_RESIDENCY_PRIORITY priority = D3D12_RESIDENCY_PRIORITY_HIGH;
					device1->SetResidencyPriority(1u, &pageable, &priority);
				}
			}
			const uint64_t bytes = d3d->GetResourceAllocationInfo(0u, 1u, &resourceDesc).SizeInBytes;
			const uint64_t total = g_slAllocatedBytes.fetch_add(bytes) + bytes;
			if (bytes >= (1ull << 20)) {
				spdlog::info("Streamline allocated {:.1f} MiB ({}x{}), {:.1f} MiB in all", double(bytes) / 1048576.0,
					resourceDesc.Width, resourceDesc.Height, double(total) / 1048576.0);
			}
			out.native = resource;
			return out;
		}
		void SlReleaseResource(sl::Resource* resource, void* device) {
			if (!resource || !resource->native) return;
			auto* native = static_cast<ID3D12Resource*>(resource->native);
			if (auto* d3d = static_cast<ID3D12Device*>(device)) {
				const D3D12_RESOURCE_DESC resourceDesc = native->GetDesc();
				g_slAllocatedBytes.fetch_sub(d3d->GetResourceAllocationInfo(0u, 1u, &resourceDesc).SizeInBytes);
			}
			native->Release();
			resource->native = nullptr;
		}
		std::wstring GetExePath() {
			WCHAR buffer[MAX_PATH] = { 0 };
			GetModuleFileNameW(NULL, buffer, MAX_PATH);
			std::wstring::size_type pos = std::wstring(buffer).find_last_of(L"\\/");
			return std::wstring(buffer).substr(0, pos);
		}

		bool InitSL() noexcept
		{
			// Builds of Streamline that are not NVIDIA's are allowed.
			if (!sl::security::verifyEmbeddedSignature(L"sl.interposer.dll")) {
				spdlog::warn("sl.interposer.dll has no valid NVIDIA signature.");
			}
			HMODULE module = LoadLibraryW(L"sl.interposer.dll");
			if (!module) {
				spdlog::error("Failed to load sl.interposer.dll, ensure it is in the correct directory.");
				return false;
			}
			if (!g_dx12Streamline.Resolve(module) || !g_dx12Streamline.init || !g_dx12Streamline.shutdown) {
				spdlog::error("sl.interposer.dll lacks Streamline's D3D12 entry points.");
				return false;
			}

			sl::Preferences pref{};
			pref.showConsole = false; // for debugging, set to false in production
			pref.logLevel = [] { const char* v = std::getenv("BASICRHI_STREAMLINE_LOG"); return v && v[0] == '1' ? sl::LogLevel::eVerbose : sl::LogLevel::eDefault; }();
			auto path = GetExePath() + L"\\NVSL";
			const wchar_t* path_wchar = path.c_str();
			pref.pathsToPlugins = { &path_wchar }; // change this if Streamline plugins are not located next to the executable
			pref.numPathsToPlugins = 1; // change this if Streamline plugins are not located next to the executable
			pref.pathToLogsAndData = {}; // change this to enable logging to a file
			pref.logMessageCallback = SlLogMessageCallback; // highly recommended to track warning/error messages in your callback
			pref.allocateCallback = SlAllocateResource;
			pref.releaseCallback = SlReleaseResource;
			pref.engine = sl::EngineType::eCustom; // If using UE or Unity
			pref.engineVersion = "0.0.1"; // Optional version
			pref.projectId = "72a89ee2-1139-4cc5-8daa-d27189bed781"; // Optional project id
			sl::Feature myFeatures[] = { sl::kFeatureDLSS, sl::kFeatureDLSS_RR };
			pref.featuresToLoad = myFeatures;
			pref.numFeaturesToLoad = _countof(myFeatures);
			pref.renderAPI = sl::RenderAPI::eD3D12;
			pref.flags |= sl::PreferenceFlags::eUseManualHooking;
			if (SL_FAILED(res, g_dx12Streamline.init(pref, sl::kSDKVersion)))
			{
				// Handle error, check the logs
				if (res == sl::Result::eErrorDriverOutOfDate) { /* inform user */ }
				// and so on ...
				return false;
			}
			return true;
		}
	#else
		bool InitSL() noexcept
		{
			return false;
		}
	#endif

		// slInit needs no device, and takes about a second. PrewarmD3D12Streamline starts it early; the next
		// Streamline device creation takes the result. Both run on the thread that creates the device.
		std::future<bool>& StreamlinePrewarm() noexcept
		{
			static std::future<bool> prewarm;
			return prewarm;
		}

		bool TakeOrInitSL() noexcept
		{
			if (auto& prewarm = StreamlinePrewarm(); prewarm.valid()) {
				return prewarm.get();
			}
			return InitSL();
		}

	}

	void Dx12Device::Shutdown() noexcept {

		// Clear DRED globals before tearing down the device
		g_dredDevice = nullptr;
		g_dredImpl = nullptr;
		g_dredReportState.store(0, std::memory_order_release);
		g_breakCallback = nullptr;
		Dx12TapDeviceGone(this);

		Dx12WaitQueueIdle(*queues.get(gfxHandle));
		Dx12WaitQueueIdle(*queues.get(compHandle));
		Dx12WaitQueueIdle(*queues.get(copyHandle));
		// Also drain any dynamically-created queues
		for (auto& slot : queues.slots) {
			if (slot.alive) Dx12WaitQueueIdle(slot.obj);
		}
		for (auto& slot : queues.slots) {
			if (slot.alive) Dx12DestroyTracyGpuContext(slot.obj);
		}
		// Releases still queued run now; everything destroyed below is released at once.
		deferredFrees.SetOn(false);
		if (pipelineCache.library) {
			Dx12SavePipelineCache(this);
			const std::unique_lock lock(pipelineCache.mutex);
			Dx12ClosePipelineCacheLocked(this);
		}

		lateCopies.Clear();
		swapchains.clear();
		queryPools.clear();
		heaps.clear();
		timelines.clear();
		commandLists.clear();
		allocators.clear();
		descHeaps.clear();
		commandSignatures.clear();
		pipelines.clear();
		pipelineLayouts.clear();
		samplers.clear();
		accelerationStructures.clear();
		resources.clear();
		{
			// A resource holds its device.
			const std::lock_guard lock(crashMarkers.mutex);
			crashMarkers.mapped = nullptr;
			crashMarkers.gpu = 0;
			crashMarkers.buffer.Reset();
		}

		queues.clear();
		gfxHandle = {}; compHandle = {}; copyHandle = {};

#if BUILD_TYPE == BUILD_DEBUG
		// Hold a temporary ref so we can report AFTER we drop our member refs.
		Microsoft::WRL::ComPtr<ID3D12Device> devForReport = pNativeDevice;
#endif

		// Drop SL Proxy objects
		pSLProxyDevice.Reset();
		pSLProxyFactory.Reset();

	#if BASICRHI_ENABLE_STREAMLINE
		if (steamlineInitialized && !streamlineHostOwned) {
			g_dx12Streamline.shutdown();
		}
	#endif

		// Drop DXGI objects
		adapter.Reset();
		pNativeFactory.Reset();

		pNativeDevice.Reset();

#if BUILD_TYPE == BUILD_DEBUG
		Dx12ReportLiveObjects(devForReport.Get(), "Dx12Device::Shutdown - D3D12 live objects (post-release)");
		DxgiReportLiveObjects("Dx12Device::Shutdown - DXGI live objects (post-release)");
		devForReport.Reset();
#endif

		Dx12ShutdownReShapeRuntime(this);
	}


	namespace {
		/**
		 * @brief The live ledger's totals by site and kind to a_path (D3D12 counts no single allocations), and every live resource
		 * to a_path + ".resources.csv": its bytes, whether it owns its memory (committed), is placed in a heap or packed into one.
		 */
		void d_setDeferredFrees(Device* d, bool on) noexcept {
			if (auto* impl = d ? static_cast<Dx12Device*>(d->impl) : nullptr) impl->deferredFrees.SetOn(on);
		}
		void d_setDeferredEpoch(Device* d, uint64_t epoch) noexcept {
			if (auto* impl = d ? static_cast<Dx12Device*>(d->impl) : nullptr) impl->deferredFrees.SetEpoch(epoch);
		}
		DeferredFreeResult d_freeOneDeferred(Device* d, DeferredFreeChooser chooser, void* ctx) noexcept {
			auto* impl = d ? static_cast<Dx12Device*>(d->impl) : nullptr;
			return impl ? impl->deferredFrees.FreeOne(chooser, ctx) : DeferredFreeResult{};
		}
		uint32_t d_freeAllDeferred(Device* d) noexcept {
			auto* impl = d ? static_cast<Dx12Device*>(d->impl) : nullptr;
			return impl ? impl->deferredFrees.FreeAll() : 0u;
		}
		DeferredFreeStats d_deferredFrees(const Device* d) noexcept {
			auto* impl = d ? static_cast<Dx12Device*>(d->impl) : nullptr;
			return impl ? impl->deferredFrees.Stats() : DeferredFreeStats{};
		}

		Result d_writeLiveMemoryCsv(const Device* d, const char* a_path) noexcept {
			auto* impl = d ? static_cast<Dx12Device*>(d->impl) : nullptr;
			if (!impl || !a_path || !*a_path) return Result::InvalidArgument;
			try {
				static const char* const names[] = { "root-constant pages", "preprocess pages", "descriptor heaps", "buffers", "textures", "heaps", "imports", "other" };
				static const char* const kinds[] = { "device-local", "ReBAR", "system" };
				static_assert(std::size(names) == kLiveSites && std::size(kinds) == kLiveKinds);
				bool written = false;
				if (FILE* file = std::fopen(a_path, "w")) {
					std::fprintf(file, "bytes,count,site,kind\n");
					for (uint32_t site = 0; site < kLiveSites; ++site)
						for (uint32_t kind = 0; kind < kLiveKinds; ++kind)
							if (const uint64_t n = g_dx12LiveCount[site][kind].load(std::memory_order_relaxed))
								std::fprintf(file, "%llu,%llu,%s,%s\n", static_cast<unsigned long long>(g_dx12LiveBytes[site][kind].load(std::memory_order_relaxed)),
									static_cast<unsigned long long>(n), names[site], kinds[kind]);
					written = std::fclose(file) == 0;
				}
				struct Row { uint64_t bytes = 0; bool texture = false; bool committed = false; bool packed = false; bool placed = false; uint32_t width = 0, height = 0, layers = 0, mips = 0, format = 0; ID3D12Resource* res = nullptr; std::string name; std::vector<DXGI_FORMAT> castableFormats; };
				std::vector<Row> rows;
				{
					std::shared_lock lock(impl->resources.mutex);
					rows.reserve(impl->resources.slots.size());
					for (const auto& slot : impl->resources.slots) {
						if (!slot.alive || !slot.obj.res) continue;
						const auto& r = slot.obj;
						Row row;
						row.texture = r.kind == Dx12ResourceKind::Texture;
						row.committed = r.live != nullptr;
						row.packed = r.packed;
						row.placed = r.placedHeap != nullptr;
						row.format = static_cast<uint32_t>(r.fmt);
						if (row.texture) {
							row.width = r.tex.w; row.height = r.tex.h; row.layers = (std::max)(r.tex.arraySize, r.tex.depth); row.mips = r.tex.mips;
						} else {
							row.bytes = r.buf.size;
							row.width = static_cast<uint32_t>((std::min<uint64_t>)(r.buf.size, UINT32_MAX));
						}
						if (r.packed) row.name = r.name;
						row.res = r.res.Get();
						row.res->AddRef();
						row.castableFormats = r.castableFormats;
						rows.push_back(std::move(row));
					}
				}
				for (auto& row : rows) {
					if (row.texture && impl->pNativeDevice) {
						row.bytes = Dx12TextureBytes(impl->pNativeDevice.Get(), row.res, row.castableFormats);
					}
					if (row.name.empty()) row.name = Dx12KeptName(row.res);
					row.res->Release();
					row.res = nullptr;
				}
				std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.bytes > b.bytes; });
				FILE* file = std::fopen((std::string(a_path) + ".resources.csv").c_str(), "w");
				if (!file) return Result::Failed;
				std::fprintf(file, "bytes,texture,committed,placed,packed,width,height,layers,mips,format,name\n");
				for (const auto& row : rows)
					std::fprintf(file, "%llu,%d,%d,%d,%d,%u,%u,%u,%u,%u,%s\n", static_cast<unsigned long long>(row.bytes), row.texture ? 1 : 0, row.committed ? 1 : 0,
						row.placed ? 1 : 0, row.packed ? 1 : 0, row.width, row.height, row.layers, row.mips, row.format, row.name.c_str());
				return std::fclose(file) == 0 && written ? Result::Ok : Result::Failed;
			} catch (...) {
				return Result::Failed;
			}
		}
	}

	const DeviceVTable g_devvt = {
		&d_createPipelineFromStream,
		&d_createWorkGraph,
		&d_createPipelineLayout,
		&d_createCommandSignature,
		&d_createCommandAllocator,
		&d_createCommandList,
		&d_createSwapchain,
		&d_createDescriptorHeap,
		&d_createConstantBufferView,
		&d_createShaderResourceView,
		&d_createUnorderedAccessView,
		&d_createRenderTargetView,
		&d_createDepthStencilView,
		&d_createSampler,
		&d_createCommittedResource,
		&d_createTimeline,
		&d_createHeap,
		&d_createPlacedResource,
		&d_createQueryPool,
		&d_getAccelerationStructurePrebuildInfo,
		&d_createAccelerationStructure,
		&d_getAccelerationStructureDeviceAddress,
		&d_getBufferDeviceAddress,
		&d_getBufferViewRef,
		&d_getRayTracingShaderGroupHandles,
		&d_setRayTracingPipelineStackSize,
		&d_getRayTracingAccelerationStructureOperationPrebuildInfo,
		&d_getOpacityMicromapArrayPrebuildInfo,

		&d_destroySampler,
		&d_destroyPipelineLayout,
		&d_destroyPipeline,
		&d_destroyWorkGraph,
		&d_destroyCommandSignature,
		&d_destroyCommandAllocator,
		&d_destroyCommandList,
		&d_destroySwapchain,
		&d_destroyDescriptorHeap,
		&d_destroyBuffer,
		&d_destroyTexture,
		&d_destroyTimeline,
		&d_destroyHeap,
		&d_destroyQueryPool,
		&d_destroyAccelerationStructure,

		&d_getQueue,
		&d_createQueue,
		&d_destroyQueue,
		&d_waitIdle,
		&d_flushDeletionQueue,
		&d_getDescriptorHandleIncrementSize,
		&d_getTimestampCalibration,
		&d_getCopyableFootprints,
		&d_getResourceAllocationInfo,
		&d_queryFeatureInfo,
		&d_setResidencyPriority,
		&d_queryVideoMemoryInfo,

		&d_setNameBuffer,
		&d_setNameTexture,
		&d_setNameSampler,
		&d_setNamePipelineLayout,
		&d_setNamePipeline,
		&d_setNameCommandSignature,
		&d_setNameDescriptorHeap,
		&d_setNameTimeline,
		&d_setNameHeap,
		&d_checkDebugMessages,
		&d_getDebugInstrumentationCapabilities,
		&d_getDebugInstrumentationState,
		&d_getDebugInstrumentationFeatureCount,
		&d_copyDebugInstrumentationFeatures,
		&d_getDebugInstrumentationPipelineCount,
		&d_copyDebugInstrumentationPipelines,
		&d_getDebugInstrumentationPipelineUsageCount,
		&d_copyDebugInstrumentationPipelineUsages,
		&d_getDebugInstrumentationDiagnosticCount,
		&d_copyDebugInstrumentationDiagnostics,
		&d_getDebugInstrumentationIssueCount,
		&d_copyDebugInstrumentationIssues,
		&d_setDebugGlobalInstrumentationMask,
		&d_setDebugPipelineInstrumentationMask,
		&d_setDebugSynchronousRecording,
		&d_setDebugTexelAddressing,
		&d_createIndirectPipelineSet,
		&d_updateIndirectPipelineSet,
		&d_destroyIndirectPipelineSet,
		&d_setNameIndirectPipelineSet,
		&d_destroyDevice,
		24u,
		&d_createCompletionWait,
		&d_createCommandAllocatorForQueue,
		&d_createSecondaryCommandList,
		&d_openPipelineCache,
		&d_savePipelineCache,
		&d_getPipelineCacheStats,
		&d_queryFormatSupport,
		&d_createSwapchainFromDesc,
		&d_retargetBufferViewRef,
		&d_hasBufferViewRef,
		&d_missingRequiredFeatures,
		&d_setBufferViewRefSlots,
		&d_writeLiveMemoryCsv,
		&d_setDeferredFrees,
		&d_setDeferredEpoch,
		&d_freeOneDeferred,
		&d_freeAllDeferred,
		&d_deferredFrees,
		&d_copyShaderResourceViews,
		&d_createReservedBuffer
	};

	const QueueVTable g_qvt = {
		&q_submit,
		&q_signal,
		&q_wait,
		&q_checkDebugMessages,
		&q_setName,
		&q_initializeTracyGpuContext,
		&q_hasTracyGpuContext,
		&q_tracyGpuFrameBegin,
		5u,
		&q_progress,
		&q_updateBufferTiles };

	const CommandAllocatorVTable g_calvt = {
		&ca_reset,
		2u,
		&ca_trim,
		false
	};

	const CommandListVTable g_clvt = {
		&cl_end,
		&cl_reset,
		&cl_beginPass,
		&cl_endPass,
		&cl_barrier,
		&cl_bindLayout,
		&cl_bindPipeline,
		&cl_setVB,
		&cl_setIB,
		&cl_draw,
		&cl_drawIndexed,
		&cl_dispatch,
		&cl_buildAccelerationStructures,
		&cl_copyAccelerationStructure,
		&cl_writeAccelerationStructureProperties,
		&cl_traceRays,
		&cl_traceRaysIndirect,
		&cl_executeIndirectRtasOperations,
		&cl_buildOpacityMicromapArrays,
		cl_clearRTV_slot,
		cl_clearDSV_slot,
		&cl_executeIndirect,
		&cl_setDescriptorHeaps,
		&cl_clearUavUint,
		&cl_clearUavFloat,
		&cl_copyTextureToBuffer,
		&cl_copyBufferToTexture,
		&cl_copyTextureRegion,
		&cl_copyBufferRegion,
		&cl_writeTimestamp,
		&cl_beginQuery,
		&cl_endQuery,
		&cl_resolveQueryData,
		&cl_resetQueries,
		&cl_pushConstants,
		&cl_setPrimitiveTopology,
		&cl_dispatchMesh,
		&cl_setWorkGraph,
		&cl_dispatchWorkGraph,
		&cl_setName,
		&cl_setDebugInstrumentationContext,
		&cl_beginTracyGpuZone,
		&cl_endTracyGpuZone,
		9u,
		&cl_endChecked,
		&cl_beginDebugLabel,  // PIX events (BeginEvent with a UTF-16 name)
		&cl_endDebugLabel,
		&cl_insertDebugLabel,
		nullptr,  // preprocessIndirect: the driver preprocesses inside ExecuteIndirect
		&cl_beginSecondary,
		&cl_executeCommands,
		&cl_setStencilRef,
		&cl_setBlendFactor,
		&cl_setViewports,
		&cl_setScissors,
#if BASICRHI_ENABLE_MEMORY_TAP
		&cl_noteDescriptors,
#endif
	};
	const SwapchainVTable g_scvt = {
		&sc_count,
		&sc_curr,
		//&sc_rtv,
		&sc_img,
		&sc_present,
		&sc_resizeBuffers,
		&sc_setName,
		7u,
		&sc_caps,
		&sc_isColorSpaceSupported,
		&sc_setColorSpace,
		&sc_colorSpace,
		&sc_setHdrMetadata,
		&sc_setMaximumFrameLatency,
		&sc_waitForFrameLatency,
		&sc_frameLatencyWaitableObject,
		&sc_presentCount,
		&sc_waitForPresent,
		&sc_acquirePoint,
		&sc_extent,
		&sc_format,
		&sc_resizeBuffersAfterFrames,
		&sc_imageStatus };
	const ResourceVTable g_buf_rvt = {
		&buf_map,
		&buf_unmap,
		&buf_setName,
		1
	};
	const ResourceVTable g_tex_rvt = {
		&tex_map,
		&tex_unmap,
		&tex_setName,
		1
	};
	const AccelerationStructureVTable g_asvt = {
		&as_setName,
		1u
	};
	const QueryPoolVTable g_qpvt = {
		&qp_getQueryResultInfo,
		&qp_getPipelineStatsLayout,
		&qp_setName,
		1u
	};
	const PipelineVTable g_psovt = {
		&pso_setName,
		1u
	};
	const WorkGraphVTable g_wgvt = {
		&wg_setName,
		&wg_getRequiredScratchMemorySize,
		1u
	};
	const PipelineLayoutVTable g_plvt = {
		&pl_setName,
		1u
	};
	const CommandSignatureVTable g_csvt = {
		&cs_setName,
		1u
	};
	const DescriptorHeapVTable g_dhvt = {
		&dh_setName,
		1u
	};
	const SamplerVTable g_svt = {
		&s_setName,
		1u
	};
	const TimelineVTable g_tlvt = {
		&tl_timelineCompletedValue,
		&tl_timelineHostWait,
		&tl_setName,
		2u,
		&tl_timelineHostSignal
	};
	const HeapVTable g_hevt = {
		&h_setName,
		1u
	};

	void PrewarmD3D12Streamline() noexcept
	{
	#if BASICRHI_ENABLE_STREAMLINE
		auto& prewarm = StreamlinePrewarm();
		if (prewarm.valid()) {
			return;
		}
		try {
			prewarm = std::async(std::launch::async, [] { return InitSL(); });
		} catch (...) {
			// No thread: device creation initializes Streamline itself.
		}
	#endif
	}

	// The runtime's configuration interfaces (debug layer, DRED settings). With a host's device factory they come from
	// the factory's runtime, else from the process's. CLSIDs from d3d12.h, spelled out so no GUID library is needed.
	static HRESULT Dx12GetConfigurationInterface(ID3D12DeviceFactory* factory, bool dred, REFIID riid, void** out) noexcept
	{
		static constexpr GUID kDebug = { 0xf2352aeb, 0xdd84, 0x49fe, { 0xb9, 0x7b, 0xa9, 0xdc, 0xfd, 0xcc, 0x1b, 0x4f } };
		static constexpr GUID kDred = { 0x4a75bbc4, 0x9ff4, 0x4ad8, { 0x9f, 0x18, 0xab, 0xae, 0x84, 0xdc, 0x5f, 0xf2 } };
		if (factory)
			return factory->GetConfigurationInterface(dred ? kDred : kDebug, riid, out);
		return D3D12GetDebugInterface(riid, out);
	}

	rhi::Result CreateD3D12Device(const DeviceCreateInfo& ci, DevicePtr& outPtr, bool enableStreamlineInterposer) noexcept
	{
		bool l_enableStreamline = enableStreamlineInterposer || ci.streamlineHost != nullptr;
	#if !BASICRHI_ENABLE_STREAMLINE
		l_enableStreamline = false;
	#endif

		// The host's Agility SDK factory, when it passed one.
		ComPtr<ID3D12DeviceFactory> deviceFactory;
		if (ci.d3d12DeviceFactory) {
			const HRESULT factoryHr = static_cast<IUnknown*>(ci.d3d12DeviceFactory)->QueryInterface(IID_PPV_ARGS(&deviceFactory));
			if (FAILED(factoryHr)) {
				spdlog::error("DX12 device setup: d3d12DeviceFactory is not an ID3D12DeviceFactory hr=0x{:08X}", static_cast<uint32_t>(factoryHr));
				RHI_FAIL(ToRHI(factoryHr));
			}
		}

		// Experimental features apply to devices created afterwards, so this comes first.
		const bool previewRayTracingEnabled = ci.enablePreviewRayTracing && Dx12EnablePreviewRayTracing();

		UINT flags = 0;
		if (ci.enableDebug)
		{
			ComPtr<ID3D12Debug> dbg;
			if (SUCCEEDED(Dx12GetConfigurationInterface(deviceFactory.Get(), false, IID_PPV_ARGS(&dbg)))) {
				dbg->EnableDebugLayer(), flags |= DXGI_CREATE_FACTORY_DEBUG;
				char* gpuValidation = nullptr;
				size_t gpuValidationLength = 0;
				_dupenv_s(&gpuValidation, &gpuValidationLength, "SARP_D3D12_GPU_VALIDATION");
				if (gpuValidation &&
					(std::strcmp(gpuValidation, "1") == 0 || _stricmp(gpuValidation, "true") == 0)) {
					ComPtr<ID3D12Debug1> debug1;
					if (SUCCEEDED(dbg.As(&debug1))) {
						debug1->SetEnableGPUBasedValidation(true);
						debug1->SetEnableSynchronizedCommandQueueValidation(true);
						spdlog::info("D3D12 GPU-based and synchronized command-queue validation enabled.");
					}
				}
				std::free(gpuValidation);
			}

		}

		// DRED auto-breadcrumbs instrument command recording inside the D3D12
		// runtime. Allow profiling to distinguish that instrumentation from the
		// native driver path without changing the system-wide d3dconfig state.
		// The debug layer and crash markers both ask for DRED.
		bool enableDred = ci.enableDebug || ci.enableCrashMarkers;
		char* dredEnvironment = nullptr;
		size_t dredEnvironmentLength = 0;
		if (_dupenv_s(&dredEnvironment, &dredEnvironmentLength, "SARP_D3D12_DRED") == 0 && dredEnvironment) {
			enableDred = !(std::strcmp(dredEnvironment, "0") == 0 ||
				_stricmp(dredEnvironment, "false") == 0 ||
				_stricmp(dredEnvironment, "off") == 0);
		}
		std::free(dredEnvironment);

		ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> dredSettings;
		if (SUCCEEDED(Dx12GetConfigurationInterface(deviceFactory.Get(), true, IID_PPV_ARGS(&dredSettings)))) {
			const auto dredEnablement = enableDred
				? D3D12_DRED_ENABLEMENT_FORCED_ON
				: D3D12_DRED_ENABLEMENT_FORCED_OFF;
			dredSettings->SetAutoBreadcrumbsEnablement(dredEnablement);
			dredSettings->SetPageFaultEnablement(dredEnablement);
			dredSettings->SetBreadcrumbContextEnablement(dredEnablement);
			spdlog::info("DRED auto-breadcrumbs and page fault reporting {}.", enableDred ? "enabled" : "disabled");
		}

		auto impl = std::make_shared<Dx12Device>();
		impl->selfWeak = impl;
		impl->deferredFrees.Bind(impl.get(), &Dx12FreeDeferred);
		impl->deviceFactory = deviceFactory;
		impl->crashMarkers.enabled = ci.enableCrashMarkers;
		Dx12Device* pImpl = impl.get();
		Dx12InitializeDebugInstrumentation(pImpl, ci);

		// Native factory/device
		CreateDXGIFactory2(flags, IID_PPV_ARGS(&impl->pNativeFactory));
		impl->steamlineInitialized = false;
		impl->pSLProxyFactory = impl->pNativeFactory;

		ComPtr<IDXGIAdapter1> adapter;
		if (ci.nativeAdapter) {
			const HRESULT adapterHr = static_cast<IDXGIAdapter*>(ci.nativeAdapter)->QueryInterface(IID_PPV_ARGS(&adapter));
			if (FAILED(adapterHr)) {
				spdlog::error("DX12 device setup: supplied native adapter does not implement IDXGIAdapter1");
				RHI_FAIL(ToRHI(adapterHr));
			}
		} else if (ci.requireAdapterLuid) {
			adapter = Dx12FindAdapterByLuid(impl->pNativeFactory.Get(), ci.adapterLuid);
		} else {
			adapter = Dx12ChooseAdapter(impl->pNativeFactory.Get(), !deviceFactory);
		}
		if (!adapter) {
			spdlog::error(ci.requireAdapterLuid ? "DX12 device setup: the requested adapter is missing, a software adapter, or below D3D feature level 12_0"
				: "DX12 device setup: failed to find a hardware adapter supporting D3D feature level 12_0 and enhanced barriers");
			RHI_FAIL(Result::Unsupported);
		}
		adapter.As(&impl->adapter);
		DXGI_ADAPTER_DESC1 adapterDesc{};
		adapter->GetDesc1(&adapterDesc);
		spdlog::info(
			"DX12 device setup: selected adapter '{}' vendor=0x{:04X} device=0x{:04X} dedicatedVideoMemoryMiB={} flags=0x{:X}",
			Dx12AdapterName(adapter.Get()),
			adapterDesc.VendorId,
			adapterDesc.DeviceId,
			static_cast<unsigned long long>(adapterDesc.DedicatedVideoMemory / (1024ull * 1024ull)),
			adapterDesc.Flags);
		{
			// BASICRHI_DX12_SPLIT_CALLS: 1 or 0 for any vendor's driver, to see whether a driver still needs the split.
			const char* split = std::getenv("BASICRHI_DX12_SPLIT_CALLS");
			constexpr UINT kNvidia = 0x10DE;
			impl->splitMovedLists = split && *split ? *split == '1' : adapterDesc.VendorId == kNvidia;
		}

		bool reshapeWrappedDevice = false;
	#if BASICRHI_ENABLE_RESHAPE
		if (ci.instrumentation.enableRuntimeInstrumentation) {
			reshapeWrappedDevice = Dx12InitializeReShapeRuntime(pImpl, ci);
		}
	#endif

		if (reshapeWrappedDevice) {
			ComPtr<IDXGIFactory7> reshapeFactory;
			const HRESULT reshapeFactoryHr = CreateDXGIFactory2(flags, IID_PPV_ARGS(&reshapeFactory));
			if (FAILED(reshapeFactoryHr)) {
				RHI_FAIL(ToRHI(reshapeFactoryHr));
			}

			// The initial factory was created before the ReShape layer DLL was loaded, so
			// swapchains from that factory return native backbuffers. Refresh the factory now
			// that the layer is active so GetBuffer returns wrapped resources that match the
			// wrapped device stored in pNativeDevice.
			impl->pSLProxyFactory = reshapeFactory;
		}

		if (!reshapeWrappedDevice) {
			ComPtr<ID3D12Device> base;
			// The D3D12 debug layer must be enabled before device creation.  Calling
			// EnableDebugLayer after D3D12CreateDevice leaves the device's InfoQueue
			// silent, which hid the validation reason for command-list Close failures.
			if (ci.enableDebug) {
				ComPtr<ID3D12Debug> debugController;
				if (SUCCEEDED(Dx12GetConfigurationInterface(deviceFactory.Get(), false, IID_PPV_ARGS(&debugController))))
					debugController->EnableDebugLayer();
			}
			const HRESULT createDeviceHr = deviceFactory ?
				deviceFactory->CreateDevice(impl->adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&base)) :
				D3D12CreateDevice(impl->adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&base));
			if (FAILED(createDeviceHr)) {
				spdlog::error(
					"DX12 device setup: D3D12CreateDevice failed for adapter '{}' hr=0x{:08X}",
					Dx12AdapterName(adapter.Get()),
					static_cast<uint32_t>(createDeviceHr));
				RHI_FAIL(ToRHI(createDeviceHr));
			}
			if (ci.d3d12DeviceCreated)
				ci.d3d12DeviceCreated(base.Get());

			auto hasDevice10 = base.As(&impl->pNativeDevice);
			if (FAILED(hasDevice10)) {
				// Enhanced barriers and the newer interfaces come with ID3D12Device10: an Agility SDK or a recent Windows runtime.
				spdlog::error("DX12 device setup: the D3D12 runtime has no ID3D12Device10 (needs Agility SDK 1.7 or newer, or a Windows runtime "
					"with enhanced barriers) hr=0x{:08X}", static_cast<uint32_t>(hasDevice10));
				RHI_FAIL(ToRHI(hasDevice10));
			}
		}

		// Queried on the native device: the Streamline proxy doesn't need to know these interfaces.
		if (previewRayTracingEnabled && impl->pNativeDevice) {
			impl->previewRayTracingEnabled = true;
			const HRESULT raytracing2Hr = impl->pNativeDevice.As(&impl->pNativeDeviceRaytracing2);
			if (FAILED(raytracing2Hr)) {
				spdlog::warn("DX12 device setup: ID3D12DeviceRaytracing2 unavailable hr=0x{:08X}", static_cast<uint32_t>(raytracing2Hr));
			}
		}

		if (reshapeWrappedDevice && l_enableStreamline)
		{
			spdlog::warn("Disabling Streamline because GPU-Reshape instrumentation is enabled for this device.");
			Dx12AppendInstrumentationDiagnostic(
				pImpl,
				DebugInstrumentationDiagnosticSeverity::Warning,
				"Streamline is disabled while GPU-Reshape instrumentation is active on the same device.");
			l_enableStreamline = false;
		#if BASICRHI_ENABLE_STREAMLINE
			// A prewarmed slInit this device was meant to take is not used.
			if (auto& prewarm = StreamlinePrewarm(); prewarm.valid() && prewarm.get()) {
				g_dx12Streamline.shutdown();
			}
		#endif
		}

		// Streamline manual hooking setup
		if (l_enableStreamline)
		{
	#if BASICRHI_ENABLE_STREAMLINE
			// The host's Streamline is initialized already (DeviceCreateInfo::streamlineHost).
			if (ci.streamlineHost)
			{
				if (!g_dx12Streamline.Resolve(static_cast<HMODULE>(ci.streamlineHost->interposer)))
				{
					spdlog::error("DX12 device setup: the host's Streamline interposer has no D3D12 entry points.");
					RHI_FAIL(Result::Failed);
				}
			}
			else if (!TakeOrInitSL())
			{
				spdlog::error("Failed to initialize NVIDIA Streamline. DLSS will not be available.");
				l_enableStreamline = false;
			}
		}
		if (l_enableStreamline)
		{
			// Tell SL which native device to use
			if (SL_FAILED(res, g_dx12Streamline.setD3DDevice(impl->pNativeDevice.Get()))) {
				RHI_FAIL(Result::Failed);
			}

			// Manual hooking must happen after the native device is registered with Streamline.
			// Upgrading the factory first causes plugin initialization to observe an active API hook
			// without any device having been provided via slSetD3DDevice.
			{
				IDXGIFactory* fac = impl->pSLProxyFactory.Get();
				if (SL_FAILED(res, g_dx12Streamline.upgradeInterface(reinterpret_cast<void**>(&fac)))) {
					RHI_FAIL(Result::Failed);
				}
				impl->pSLProxyFactory.Attach(static_cast<IDXGIFactory7*>(fac));
			}

			// Make proxy device via slUpgradeInterface
			impl->pSLProxyDevice = impl->pNativeDevice;
			{
				ID3D12Device* dev = impl->pSLProxyDevice.Get();
				if (SL_FAILED(res, g_dx12Streamline.upgradeInterface(reinterpret_cast<void**>(&dev)))) {
					RHI_FAIL(Result::Failed);
				}
				impl->pSLProxyDevice.Attach(dev);
			}
			impl->steamlineInitialized = true;
			impl->streamlineHostOwned = ci.streamlineHost != nullptr;
	#else
			l_enableStreamline = false;
			impl->pSLProxyDevice = impl->pNativeDevice;
	#endif
		}
		else
		{
			impl->pSLProxyDevice = impl->pNativeDevice;
		}

		spdlog::info(
			"DX12 device setup: streamlineEnabled={} nativeDevice10={} proxyDevice={} samePointer={}",
			l_enableStreamline,
			static_cast<const void*>(impl->pNativeDevice.Get()),
			static_cast<const void*>(impl->pSLProxyDevice.Get()),
			impl->pNativeDevice.Get() == impl->pSLProxyDevice.Get());
		if (l_enableStreamline)
		{
	#if BASICRHI_ENABLE_STREAMLINE
			ID3D12Device* extractedNativeDevice = nullptr;
			if (SL_FAILED(res, g_dx12Streamline.getNativeInterface(impl->pSLProxyDevice.Get(), reinterpret_cast<void**>(&extractedNativeDevice))) || !extractedNativeDevice) {
				spdlog::warn(
					"DX12 device setup: slGetNativeInterface(proxyDevice) failed proxyDevice={}",
					static_cast<const void*>(impl->pSLProxyDevice.Get()));
			}
			else {
				spdlog::info(
					"DX12 device setup: proxy->native extractedDevice={} matchesStoredNative={}",
					static_cast<const void*>(extractedNativeDevice),
					extractedNativeDevice == impl->pNativeDevice.Get());
				extractedNativeDevice->Release();
			}
	#endif
		}

		if (ci.enableDebug) {
			EnableDebug(impl->pNativeDevice.Get());
		}
		// BASICRHI_DX12_BACKGROUND_WORK=0: the driver neither profiles pipelines nor recompiles them on idle CPU cores, to tell whether a
		// fault that needs a quiet CPU comes from that. Windows allows it only in developer mode.
		if (const char* background = std::getenv("BASICRHI_DX12_BACKGROUND_WORK"); background && *background == '0') {
			ComPtr<ID3D12Device6> device6;
			HRESULT hr = impl->pNativeDevice.As(&device6);
			if (SUCCEEDED(hr))
				hr = device6->SetBackgroundProcessingMode(D3D12_BACKGROUND_PROCESSING_MODE_DISABLE_PROFILING_BY_SYSTEM,
					D3D12_MEASUREMENTS_ACTION_DISCARD_PREVIOUS, nullptr, nullptr);
			spdlog::info("DX12 device setup: background pipeline work off: HRESULT 0x{:08X}", static_cast<unsigned>(hr));
		}
		impl->packSmallBuffers = ci.smallBufferPacking == DeviceCreateInfo::SmallBufferPacking::Forced ||
			(ci.smallBufferPacking == DeviceCreateInfo::SmallBufferPacking::Default && !ci.enableDebug);

		// RGP reads D3D12 pass names only from AMD's driver extension, not from BeginEvent. The extension's DLL comes with AMD's
		// driver, so on another vendor's driver it is absent and labels stay BeginEvent only.
		if (ci.enableDebugLabels) {
			HMODULE amd = GetModuleHandleW(L"amdxc64.dll");
			if (!amd)
				amd = LoadLibraryW(L"amdxc64.dll");
			using CreateInterface = HRESULT(__cdecl*)(IUnknown*, REFIID, void**);
			const auto create = amd ? reinterpret_cast<CreateInterface>(GetProcAddress(amd, "AmdExtD3DCreateInterface")) : nullptr;
			ComPtr<Dx12AmdExtFactory> factory;
			HRESULT hr = create ? create(impl->pNativeDevice.Get(), __uuidof(Dx12AmdExtFactory), reinterpret_cast<void**>(factory.GetAddressOf())) : E_NOINTERFACE;
			if (SUCCEEDED(hr) && factory)
				hr = factory->CreateInterface(impl->pNativeDevice.Get(), __uuidof(Dx12AmdExtDevice1), reinterpret_cast<void**>(impl->amdMarkers.GetAddressOf()));
			if (impl->amdMarkers)
				spdlog::info("BasicRHI D3D12: debug labels also go to AMD's driver extension (RGP markers)");
			else
				spdlog::info("BasicRHI D3D12: no AMD driver extension for RGP markers ({}); labels are BeginEvent only", amd ? std::format("0x{:08X}", static_cast<uint32_t>(hr)) : std::string("amdxc64.dll not found"));
		}

		// Register for process-wide abnormal-exit diagnostics in every build.
		g_dredDevice = impl->pNativeDevice.Get();
		g_dredImpl = impl.get();
		g_logQueueIndirects = &Dx12LogQueueIndirectsForReport;
		g_dredReportState.store(0, std::memory_order_release);
		Dx12ForgetRemovalLogs();
		g_breakCallback = &LogDredData;

		// Queue creation: MUST go through proxy device, store both proxy+native
		auto makeQ = [&](D3D12_COMMAND_LIST_TYPE t, const wchar_t* debugName) -> QueueHandle
			{
				Dx12QueueState out{};
				D3D12_COMMAND_QUEUE_DESC qd{};
				qd.Type = t;

				// Hooked API: CreateCommandQueue must be invoked on proxy when SL enabled
				ComPtr<ID3D12CommandQueue> qProxy;
				HRESULT hr = impl->pSLProxyDevice->CreateCommandQueue(&qd, IID_PPV_ARGS(&qProxy));
				if (FAILED(hr)) { return {}; }

				out.pSLProxyQueue = qProxy;

				// Extract native queue for normal engine use to avoid proxies internally
				if (l_enableStreamline)
				{
				#if BASICRHI_ENABLE_STREAMLINE
					ID3D12CommandQueue* qNative = nullptr;
					if (SL_FAILED(res, g_dx12Streamline.getNativeInterface(out.pSLProxyQueue.Get(), (void**)&qNative)))
					{
						out.pNativeQueue = out.pSLProxyQueue;
					}
					else
					{
						out.pNativeQueue.Attach(qNative); // qNative is returned with refcount
					}
				#else
					out.pNativeQueue = out.pSLProxyQueue;
				#endif
				}
				else
				{
					out.pNativeQueue = out.pSLProxyQueue;
				}
				out.dev = impl.get();
				impl->pNativeDevice->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&out.fence));

				if (out.pNativeQueue) {
					out.pNativeQueue->SetName(debugName);
				}
				if (out.pSLProxyQueue && out.pSLProxyQueue.Get() != out.pNativeQueue.Get()) {
					out.pSLProxyQueue->SetName(debugName);
				}

				return impl->queues.alloc(out);
			};

		impl->gfxHandle  = makeQ(D3D12_COMMAND_LIST_TYPE_DIRECT,  L"DX12 Graphics Queue");
		impl->compHandle = makeQ(D3D12_COMMAND_LIST_TYPE_COMPUTE, L"DX12 Compute Queue");
		impl->copyHandle = makeQ(D3D12_COMMAND_LIST_TYPE_COPY,    L"DX12 Copy Queue");
		Dx12InitViewRefs(pImpl);

		if (ci.pipelineCachePath) {
			// A cache that cannot open leaves pipelines uncached; the device still works.
			Dx12OpenPipelineCache(pImpl, ci.pipelineCachePath);
		}

		Device d{ pImpl, &g_devvt };
		outPtr = MakeDevicePtr(&d, impl);
		return Result::Ok;
	}

	namespace dx12 {
		// The name the resource's maker gave it, or an empty one.
		static std::string NativeName(ID3D12Resource* resource) noexcept {
			wchar_t name[128]{};
			UINT size = sizeof(name) - sizeof(wchar_t);
			std::string out;
			if (FAILED(resource->GetPrivateData(WKPDID_D3DDebugObjectNameW, &size, name))) return out;
			for (const wchar_t* c = name; *c; ++c) out.push_back(*c < 128 ? static_cast<char>(*c) : '?');
			return out;
		}

		Result import_resource(Device device, ID3D12Resource* resource, ResourcePtr& out) noexcept
		{
			if (!device || memcheck::BackendDeviceVTable(device.vt) != &g_devvt || !device.impl || !resource)
				return Result::InvalidArgument;

			auto* impl = static_cast<Dx12Device*>(device.impl);
			const D3D12_RESOURCE_DESC desc = resource->GetDesc();
			Microsoft::WRL::ComPtr<ID3D12Resource> retained = resource;
			Resource imported{};
			if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
				const auto handle = impl->resources.alloc(Dx12Resource(std::move(retained), desc.Width, impl));
				imported = Resource{ handle, false };
				imported.impl = impl;
				imported.vt = &g_buf_rvt;
				out = MakeBufferPtr(&device, imported, impl->selfWeak.lock());
				notes::NoteImported(handle, ResourceType::Buffer, Format::Unknown, 0, 0, 1, 1, desc.Width, NativeName(resource).c_str());
			} else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ||
				desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
				desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D) {
				const uint16_t arraySize = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
				const uint16_t depth = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.DepthOrArraySize : 1;
				const auto handle = impl->resources.alloc(Dx12Resource(std::move(retained), desc.Format,
					static_cast<uint32_t>(desc.Width), desc.Height, desc.MipLevels, arraySize,
					desc.Dimension, depth, impl));
				imported = Resource{ handle, true };
				imported.impl = impl;
				imported.vt = &g_tex_rvt;
				out = MakeTexturePtr(&device, imported, impl->selfWeak.lock());
				notes::NoteImported(handle, desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? ResourceType::Texture3D
					: desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D ? ResourceType::Texture1D : ResourceType::Texture2D,
					DxFormatOf(desc.Format), static_cast<uint32_t>(desc.Width), desc.Height, desc.DepthOrArraySize, desc.MipLevels, 0, NativeName(resource).c_str());
			} else {
				return Result::InvalidArgument;
			}
			return Result::Ok;
		}

		static void CloseExternalWin32Handle(void* value) noexcept {
			if (value) CloseHandle(static_cast<HANDLE>(value));
		}

		Result export_shared_resource(Device device, Resource resource, ExternalHandle& out) noexcept
		{
			out.Reset();
			const auto* resourceTable = memcheck::BackendTable(resource.vt);
			if (!device || memcheck::BackendDeviceVTable(device.vt) != &g_devvt || resource.impl != device.impl ||
				(resourceTable != &g_buf_rvt && resourceTable != &g_tex_rvt)) {
				return Result::InvalidArgument;
			}
			auto* impl = static_cast<Dx12Device*>(device.impl);
			auto* native = impl->resources.get(resource.GetHandle());
			if (!native || !native->res) return Result::InvalidArgument;
			// A packed buffer has no resource of its own to share (shared buffers are never packed).
			if (native->packed) return Result::InvalidArgument;
			HANDLE handle = nullptr;
			const HRESULT hr = impl->pNativeDevice->CreateSharedHandle(native->res.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
			if (FAILED(hr)) return ToRHI(hr);
			out = ExternalHandle(handle, ExternalHandleType::D3D12Resource,
				ExternalHandleImportOwnership::RetainedByCaller, &CloseExternalWin32Handle);
			return Result::Ok;
		}

		Result export_shared_heap(Device device, Heap heap, ExternalHandle& out) noexcept
		{
			out.Reset();
			if (!device || memcheck::BackendDeviceVTable(device.vt) != &g_devvt || heap.impl != device.impl || heap.vt != &g_hevt) {
				return Result::InvalidArgument;
			}
			auto* impl = static_cast<Dx12Device*>(device.impl);
			auto* native = impl->heaps.get(heap.GetHandle());
			if (!native || !native->heap) return Result::InvalidArgument;
			HANDLE handle = nullptr;
			const HRESULT hr = impl->pNativeDevice->CreateSharedHandle(native->heap.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
			if (FAILED(hr)) return ToRHI(hr);
			out = ExternalHandle(handle, ExternalHandleType::D3D12Heap,
				ExternalHandleImportOwnership::RetainedByCaller, &CloseExternalWin32Handle);
			return Result::Ok;
		}

		Result export_shared_timeline(Device device, Timeline timeline, ExternalHandle& out) noexcept
		{
			out.Reset();
			if (!device || memcheck::BackendDeviceVTable(device.vt) != &g_devvt || timeline.impl != device.impl || timeline.vt != &g_tlvt) {
				return Result::InvalidArgument;
			}
			auto* impl = static_cast<Dx12Device*>(device.impl);
			auto* native = impl->timelines.get(timeline.GetHandle());
			if (!native || !native->fence) return Result::InvalidArgument;
			HANDLE handle = nullptr;
			const HRESULT hr = impl->pNativeDevice->CreateSharedHandle(native->fence.Get(), nullptr, GENERIC_ALL, nullptr, &handle);
			if (FAILED(hr)) return ToRHI(hr);
			out = ExternalHandle(handle, ExternalHandleType::D3D12Fence,
				ExternalHandleImportOwnership::RetainedByCaller, &CloseExternalWin32Handle);
			return Result::Ok;
		}
	}

	namespace dx12 {
		uint32_t DumpTimelineHistories(Device device) noexcept
		{
			if (!device || memcheck::BackendDeviceVTable(device.vt) != &g_devvt || !device.impl)
				return 0;
			auto* impl = static_cast<Dx12Device*>(device.impl);
			uint32_t logged = 0;
			try {
				std::shared_lock lock(impl->timelines.mutex);
				for (uint32_t i = 0; i < impl->timelines.slots.size(); ++i) {
					const auto& slot = impl->timelines.slots[i];
					if (!slot.alive)
						continue;
					{
						const std::lock_guard historyLock(*slot.obj.historyMutex);
						if (slot.obj.recentSignals.empty() && slot.obj.recentWaits.empty())
							continue;
					}
					const uint64_t completed = slot.obj.fence ? slot.obj.fence->GetCompletedValue() : 0;
					Dx12LogTimelineHistory("stall report", TimelineHandle{ i, slot.generation }, slot.obj, completed);
					++logged;
				}
				// Each queue's last submissions in order. A wait marked "not reached" blocks the queue and everything after it.
				const auto describe = [&](uint32_t a_index, uint64_t a_value, bool a_wait) {
					std::string name = "?";
					uint64_t completed = 0;
					if (a_index < impl->timelines.slots.size() && impl->timelines.slots[a_index].alive) {
						name = impl->timelines.slots[a_index].obj.debugName;
						const auto& fence = impl->timelines.slots[a_index].obj.fence;
						completed = fence ? fence->GetCompletedValue() : 0;
					}
					return std::format(" {}{}{}{}", name, a_wait ? ">=" : "=", a_value, a_wait && completed < a_value ? " (not reached)" : "");
				};
				std::shared_lock queueLock(impl->queues.mutex);
				for (uint32_t q = 0; q < impl->queues.slots.size(); ++q) {
					const auto& queue = impl->queues.slots[q];
					if (!queue.alive || !queue.obj.submitLog || queue.obj.submitLog->count == 0)
						continue;
					const auto& log = *queue.obj.submitLog;
					const uint64_t first = log.count > Dx12SubmitLog::kEntries ? log.count - Dx12SubmitLog::kEntries : 0;
					// The queue's progress fence: a submission past its completed value has not finished on the GPU.
					uint64_t done = 0;
					bool progressKnown = false;
					if (queue.obj.hasProgress && queue.obj.progress.index < impl->timelines.slots.size() && impl->timelines.slots[queue.obj.progress.index].alive)
						if (const auto& fence = impl->timelines.slots[queue.obj.progress.index].obj.fence) {
							done = fence->GetCompletedValue();
							progressKnown = true;
						}
					spdlog::critical("DX12 queue {}: the last {} of {} submissions, oldest first; the GPU finished through queue progress {}", q,
						log.count - first, log.count, done);
					// The first unfinished submission is where the queue stopped: either a wait marked "not reached" holds it, or its
					// lists still run. Its lists' passes (debug labels) are named, under the queue's lock so no submission rewrites the
					// log meanwhile.
					std::unique_lock submitLock(*queue.obj.progressMutex, std::try_to_lock);
					bool named = false;
					for (uint64_t seq = first; seq < log.count; ++seq) {
						const auto& e = log.entries[seq % Dx12SubmitLog::kEntries];
						const bool unfinished = progressKnown && e.progress && e.progress > done;
						std::string text = std::format("  #{} {} thread {} lists {} progress {}{}:", e.seq, e.kind, e.thread, e.lists, e.progress,
							unfinished ? " (not done)" : "");
						for (uint8_t w = 0; w < e.waitCount; ++w) text += describe(e.waits[w].first, e.waits[w].second, true);
						text += " ->";
						for (uint8_t s = 0; s < e.signalCount; ++s) text += describe(e.signals[s].first, e.signals[s].second, false);
						spdlog::critical("{}", text);
						if (!unfinished || named || !submitLock.owns_lock())
							continue;
						named = true;
						for (const auto* list : e.firstLists) {
							if (!list)
								break;
							const size_t count = list->labels.size();
							std::string labels;
							for (size_t i = 0; i < count; ++i) {
								if (i == 4 && count > 8) {
									labels += std::format(", ... {} more", count - 8);
									i = count - 4;
								}
								labels += std::format("{}'{}'", labels.empty() ? "" : ", ", list->labels[i]);
							}
							spdlog::critical("    the queue's first unfinished submission holds list '{}', {} labels: {}", list->debugName, count, labels);
						}
					}
				}
			} catch (...) {
			}
			Dx12LogQueueIndirects(impl, true);
			// The GPU still runs the stuck work, so the crash markers name the list and the label it stopped after.
			Dx12TapStuckLists stuck;
			Dx12DumpCrashMarkers(*impl, stuck);
			Dx12TapReport(impl, "stall", false, stuck);
			return logged;
		}

		std::string DescribeStalledQueues(Device device, bool a_kick) noexcept
		{
			if (!device || memcheck::BackendDeviceVTable(device.vt) != &g_devvt || !device.impl)
				return {};
			auto* impl = static_cast<Dx12Device*>(device.impl);
			std::string text;
			try {
				std::shared_lock lock(impl->timelines.mutex);
				const auto fenceOf = [&](uint32_t a_index) -> ID3D12Fence* {
					if (a_index >= impl->timelines.slots.size() || !impl->timelines.slots[a_index].alive)
						return nullptr;
					return impl->timelines.slots[a_index].obj.fence.Get();
				};
				std::shared_lock queueLock(impl->queues.mutex);
				for (uint32_t q = 0; q < impl->queues.slots.size(); ++q) {
					const auto& queue = impl->queues.slots[q];
					if (!queue.alive || !queue.obj.submitLog || queue.obj.submitLog->count == 0 || !queue.obj.hasProgress)
						continue;
					ID3D12Fence* progress = fenceOf(queue.obj.progress.index);
					if (!progress)
						continue;
					const uint64_t done = progress->GetCompletedValue();
					const auto& log = *queue.obj.submitLog;
					const uint64_t first = log.count > Dx12SubmitLog::kEntries ? log.count - Dx12SubmitLog::kEntries : 0;
					text += std::format("{}queue {} done {} of {}", text.empty() ? "" : "; ", q, done, log.count);
					for (uint64_t seq = first; seq < log.count; ++seq) {
						const auto& e = log.entries[seq % Dx12SubmitLog::kEntries];
						if (!e.progress || e.progress <= done)
							continue;
						text += std::format(", first unfinished #{} waits", e.seq);
						if (e.waitCount == 0)
							text += " nothing";
						for (uint8_t w = 0; w < e.waitCount; ++w) {
							const auto [index, value] = e.waits[w];
							ID3D12Fence* fence = fenceOf(index);
							const uint64_t completed = fence ? fence->GetCompletedValue() : 0;
							text += std::format(" '{}'>={} (completed {})", impl->timelines.slots[index].obj.debugName, value, completed);
							// A wait the fence has already passed should have released the queue. Signalling the fence again from the
							// CPU, at the value it holds, wakes a queue whose wake-up was lost and changes nothing for one that was not.
							if (a_kick && fence && completed >= value && completed != UINT64_MAX) {
								const bool kicked = SUCCEEDED(fence->Signal(completed));
								text += kicked ? " re-signalled" : " re-signal failed";
							}
						}
						break;
					}
				}
			} catch (...) {
			}
			return text;
		}

		void EnableCaptureTables(Device device) noexcept
		{
			if (!device || memcheck::BackendDeviceVTable(device.vt) != &g_devvt || !device.impl)
				return;
			static_cast<Dx12Device*>(device.impl)->capture.enabled.store(true);
			spdlog::info("DX12 capture tables: on; views, samplers and graphics pipelines made from now on are recorded");
		}

		bool CaptureTablesEnabled(Device device) noexcept
		{
			return device && memcheck::BackendDeviceVTable(device.vt) == &g_devvt && device.impl && static_cast<Dx12Device*>(device.impl)->capture.enabled.load(std::memory_order_relaxed);
		}

		bool DescribeDescriptorSlot(Device device, DescriptorHeapHandle heap, uint32_t slot, DescriptorSlotInfo& out) noexcept
		{
			out = {};
			if (!CaptureTablesEnabled(device))
				return false;
			auto* impl = static_cast<Dx12Device*>(device.impl);
			auto* H = impl->descHeaps.get(heap);
			if (!H)
				return false;
			D3D12_CPU_DESCRIPTOR_HANDLE handle = H->cpuStart;
			handle.ptr += SIZE_T(slot) * H->inc;
			std::lock_guard lock(impl->capture.mutex);
			const auto found = impl->capture.slots.find(handle.ptr);
			if (found == impl->capture.slots.end())
				return false;
			out.kind = found->second.kind;
			if (auto* resource = found->second.resource.Get()) {
				resource->AddRef();
				out.resource = resource;
			}
			std::memcpy(out.desc, found->second.desc, sizeof(out.desc));
			return true;
		}

		void EnumerateBufferResources(Device device, std::vector<BufferResourceInfo>& out) noexcept
		{
			out.clear();
			if (!device || memcheck::BackendDeviceVTable(device.vt) != &g_devvt || !device.impl)
				return;
			auto* impl = static_cast<Dx12Device*>(device.impl);
			std::unordered_set<ID3D12Resource*> seen;
			std::shared_lock lock(impl->resources.mutex);
			for (auto& slot : impl->resources.slots) {
				if (!slot.alive || slot.obj.kind != Dx12ResourceKind::Buffer || !slot.obj.res)
					continue;
				ID3D12Resource* resource = slot.obj.res.Get();
				if (!seen.insert(resource).second)
					continue;
				const D3D12_RESOURCE_DESC desc = resource->GetDesc();
				resource->AddRef();
				out.push_back({ resource, resource->GetGPUVirtualAddress(), desc.Width });
			}
		}

#if BASICRHI_ENABLE_PASS_CAPTURE
		notes::Sink* BeginPassCapture(const CommandList& list, const char* pass) noexcept
		{
			return Dx12BeginPassCapture(list, pass);
		}
		void EndPassCapture(notes::Sink* sink) noexcept { Dx12EndPassCapture(sink); }

		bool ArmPassCaptures(Device device, const PassCaptureRequest& request) noexcept
		{
			if (!CaptureTablesEnabled(device))
				return false;
			auto& tables = static_cast<Dx12Device*>(device.impl)->capture;
			std::lock_guard lock(tables.mutex);
			tables.request = request;
			tables.done.clear();
			tables.armed.store(true, std::memory_order_release);
			return true;
		}

		std::string DescribePassCaptures(Device device)
		{
			if (!CaptureTablesEnabled(device))
				return "the capture tables are off";
			auto& tables = static_cast<Dx12Device*>(device.impl)->capture;
			std::lock_guard lock(tables.mutex);
			std::string text = std::format("{} dumped", tables.done.size());
			for (const auto& name : tables.done)
				text += (&name == &tables.done.front() ? ": " : ", ") + name;
			if (const auto missing = Dx12PassesMissing(tables); !missing.empty())
				text += "; not seen with work: " + missing;
			return text;
		}

		bool PassCapturesPending(Device device) noexcept
		{
			if (!CaptureTablesEnabled(device))
				return false;
			auto& tables = static_cast<Dx12Device*>(device.impl)->capture;
			std::lock_guard lock(tables.mutex);
			return tables.writing.load(std::memory_order_acquire) != 0 || (tables.armed.load(std::memory_order_acquire) && !Dx12PassesMissing(tables).empty());
		}
#else
		notes::Sink* BeginPassCapture(const CommandList&, const char*) noexcept { return nullptr; }
		void EndPassCapture(notes::Sink*) noexcept {}
		bool ArmPassCaptures(Device, const PassCaptureRequest&) noexcept { return false; }
		std::string DescribePassCaptures(Device) { return "this build has no pass captures"; }
		bool PassCapturesPending(Device) noexcept { return false; }
#endif

		bool DescribePipeline(Device device, PipelineHandle pipeline, PipelineCaptureInfo& out) noexcept
		{
			if (!CaptureTablesEnabled(device))
				return false;
			auto* impl = static_cast<Dx12Device*>(device.impl);
			std::shared_ptr<const PipelineCaptureInfo> info;
			{
				std::lock_guard lock(impl->capture.mutex);
				const auto found = impl->capture.pipelines.find((uint64_t(pipeline.generation) << 32) | pipeline.index);
				if (found == impl->capture.pipelines.end())
					return false;
				info = found->second;
			}
			out = *info;
			return true;
		}
	}

	namespace debug {
		std::vector<InstrumentationExecutionDetailSnapshot> GetInstrumentationExecutionDetails(
			Device device,
			const DebugInstrumentationIssue& issue) {
			(void)issue;
			std::vector<InstrumentationExecutionDetailSnapshot> details;
			if (!device || memcheck::BackendDeviceVTable(device.vt) != &g_devvt || !device.impl) {
				return details;
			}

			#if BASICRHI_ENABLE_RESHAPE
			auto* impl = static_cast<Dx12Device*>(device.impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			return Dx12CollectExecutionDetailSnapshotsUnlocked(impl->debugInstrumentation, issue);
			#else
			return details;
			#endif
		}

		bool RetainInstrumentationExecutionDetail(
			Device device,
			uint64_t detailId) {
			if (!device || memcheck::BackendDeviceVTable(device.vt) != &g_devvt || !device.impl || !detailId) {
				return false;
			}

			#if BASICRHI_ENABLE_RESHAPE
			auto* impl = static_cast<Dx12Device*>(device.impl);
			std::lock_guard guard(impl->debugInstrumentation.mutex);
			return Dx12RetainExecutionDetailUnlocked(impl->debugInstrumentation, detailId);
			#else
			return false;
			#endif
		}
	}


}
