#pragma once
#include <cstdint>
#include <cstddef>
#include <vector>
#include <limits>
#ifdef _WIN32
#include <windows.h> // Win32 scalar types, IsDebuggerPresent; previously reached via d3dcommon.h
#else
#include <wsl/winadapter.h> // DirectX-Headers' portable Win32 scalar types (UINT, BOOL, ...)
#endif
#include <optional>
#include <array>
#include <unordered_map>
#include <memory>
#include <utility> // C++23: std::to_underlying
#include <string>
#include <cstring>
#include <atomic>
#include <mutex>

#include "resource_states.h"
#include "rhi_shader_abi.h"
#include "rhi_feature_info.h"

namespace rhi {

	// The first allocation the card refuses, and that goes to system memory instead, is logged as a warning so a slow report can be
	// read from the log; later ones are logged at debug level.
	inline bool FirstSystemMemoryFallback() {
		static std::atomic<bool> fellBack{ false };
		return !fellBack.exchange(true, std::memory_order_relaxed);
	}
	inline constexpr const char* kSystemMemoryFallbackNote =
		"From here on, what does not fit in video memory lives in system memory, which the GPU reads more slowly";

	// Optional callback invoked by BreakIfDebugging (set by DX12 backend to log DRED data)
	using BreakCallbackFn = void(*)();
	inline BreakCallbackFn g_breakCallback = nullptr;

	// Best-effort backend diagnostics for process-wide abnormal-exit handlers.
	// Unlike BreakIfDebugging, this is intentionally available in every build.
	inline void CaptureAbnormalExitDiagnostics() noexcept {
		try {
			if (g_breakCallback) g_breakCallback();
		} catch (...) {
			// Diagnostics must never obscure the original failure.
		}
	}

	inline void BreakIfDebugging() {
#if BUILD_TYPE == BUILD_DEBUG
		CaptureAbnormalExitDiagnostics();
#ifdef _WIN32
		if (IsDebuggerPresent()) {
			__debugbreak();
		}
#endif
#endif
	}
#define RHI_FAIL(x) do { rhi::BreakIfDebugging(); return (x); } while(0)

	inline constexpr uint32_t RHI_DEVICE_ABI_MIN = 1;
	inline constexpr uint32_t RHI_QUEUE_ABI_MIN = 1;
	inline constexpr uint32_t RHI_CL_ABI_MIN = 1;
	inline constexpr uint32_t RHI_SC_ABI_MIN = 1;
	inline constexpr uint32_t RHI_CA_ABI_MIN = 1;
	inline constexpr uint32_t RHI_RESOURCE_ABI_MIN = 1;
	inline constexpr uint32_t RHI_HEAP_ABI_MIN = 1;
	inline constexpr uint32_t RHI_QUERYPOOL_ABI_MIN = 1;
	inline constexpr uint32_t RHI_PIPELINE_ABI_MIN = 1;
	inline constexpr uint32_t RHI_WORKGRAPH_ABI_MIN = 1;
	inline constexpr uint32_t RHI_PIPELINELAYOUT_ABI_MIN = 1;
	inline constexpr uint32_t RHI_COMMANDSIGNATURE_ABI_MIN = 1;
	inline constexpr uint32_t RHI_INDIRECTPIPELINESET_ABI_MIN = 1;
	inline constexpr uint32_t RHI_SAMPLER_ABI_MIN = 1;
	inline constexpr uint32_t RHI_DESCRIPTORHEAP_ABI_MIN = 1;
	inline constexpr uint32_t RHI_TIMELINE_ABI_MIN = 1;
	inline constexpr uint32_t RHI_ACCELERATION_STRUCTURE_ABI_MIN = 1;

	class Device;

	namespace detail {
		// tag types for each handle family
		struct HResource {}; // "either buffer or texture" handle
		struct HView {};
		struct HSampler {};
		struct HPipeline {};
		struct HWorkGraph {};
		struct HCmdSig {};
		struct HIndirectPipelineSet {};
		struct HPipelineLayout {};
		struct HDescHeap {};
		struct HCmdAlloc {};
		struct HTimeline {};
		struct HCommandAllocator {};
		struct HCommandList {};
		struct HHeap {};
		struct HQueryPool {};
		struct HSwapChain {};
		struct HQueue {};
		struct HAccelerationStructure {};

		// forward-declared trait; default is no-op (safe in release)
		template<class Tag> struct NameOps {
			static inline void Set(Device*, uint32_t /*index*/, uint32_t /*gen*/, const char*) noexcept {}
		};
	} // namespace detail

	template<class Tag>
	struct Handle {
		uint32_t index{ 0xFFFFFFFFu };
		uint32_t generation{ 0 };
		constexpr bool valid() const noexcept { return index != 0xFFFFFFFFu && generation != 0; }
		// Two handles are equal when they name the same slot and generation.
		friend constexpr bool operator==(const Handle&, const Handle&) noexcept = default;
	};

	// hash for handles
	template<class H>
	struct HandleHash {
		size_t operator()(const H& h) const noexcept {
			// mix index + generation into one 64-bit value
			uint64_t x = (uint64_t(h.index) << 32) | uint64_t(h.generation);
			// finalizer (splitmix64-style)
			x ^= x >> 33; x *= 0xff51afd7ed558ccdULL;
			x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL;
			x ^= x >> 33;
			return static_cast<size_t>(x);
		}
	};
	// equality for handles
	template<class H>
	struct HandleEqual {
		bool operator()(const H& a, const H& b) const noexcept {
			return a.index == b.index && a.generation == b.generation;
		}
	};

	using ResourceHandle = Handle<detail::HResource>;
	using ViewHandle = Handle<detail::HView>;
	using SamplerHandle = Handle<detail::HSampler>;
	using PipelineHandle = Handle<detail::HPipeline>;
	using WorkGraphHandle = Handle<detail::HWorkGraph>;
	using CommandSignatureHandle = Handle<detail::HCmdSig>;
	using IndirectPipelineSetHandle = Handle<detail::HIndirectPipelineSet>;
	using PipelineLayoutHandle = Handle<detail::HPipelineLayout>;
	using DescriptorHeapHandle = Handle<detail::HDescHeap>;
	using TimelineHandle = Handle<detail::HTimeline>;
	using CommandAllocatorHandle = Handle<detail::HCommandAllocator>;
	using CommandListHandle = Handle<detail::HCommandList>;
	using HeapHandle = Handle<detail::HHeap>;
	using QueryPoolHandle = Handle<detail::HQueryPool>;
	using SwapChainHandle = Handle<detail::HSwapChain>;
	using QueueHandle = Handle<detail::HQueue>;
	using AccelerationStructureHandle = Handle<detail::HAccelerationStructure>;

	// ---------------- Enums & structs ----------------

	enum class Backend : uint32_t { Null, D3D12, Vulkan };
	enum class QueueKind : uint32_t { Graphics, Compute, Copy };

	// How a resource may be accessed from queues of different families.
	// Exclusive: a range/subresource belongs to one queue family at a time and
	// must be handed over with a Release/Acquire ownership barrier pair
	// (Vulkan VK_SHARING_MODE_EXCLUSIVE). Concurrent: any family may access it
	// at any time; ordering is still the caller's job (timelines). D3D12 has no
	// queue-family ownership; both values behave identically there.
	enum class QueueSharing : uint8_t { Exclusive, Concurrent };

	// Queue-family ownership transfer carried by a barrier. Release is recorded
	// on the current owner's queue after its last access, Acquire on the new
	// owner's queue before its first access; the pair must be ordered by a
	// timeline. The RHI resolves families: when both sides are the same family,
	// or the resource is QueueSharing::Concurrent, the fields are ignored and a
	// barrier whose only purpose is ownership (Common -> Common) is dropped.
	enum class QueueOwnership : uint8_t { None, Acquire, Release };
	enum class DebugInstrumentationDiagnosticSeverity : uint32_t { Info, Warning, Error };
	enum class DebugInstrumentationIssueType : uint32_t { Pipeline, ShaderFile };

	enum class Result : uint32_t
	{
		Ok = 0, // S_OK
		False = 1, // S_FALSE
		Unknown = 2, // Should not happen

		// "Success with info" (mostly Present / Desktop Duplication scenarios)
		PresentOccluded,              // DXGI_STATUS_OCCLUDED
		PresentClipped,               // DXGI_STATUS_CLIPPED
		PresentUnoccluded,            // DXGI_STATUS_UNOCCLUDED
		PresentRequired,              // DXGI_STATUS_PRESENT_REQUIRED
		NoRedirection,                // DXGI_STATUS_NO_REDIRECTION
		NoDesktopAccess,              // DXGI_STATUS_NO_DESKTOP_ACCESS
		VidPnSourceInUse,             // DXGI_STATUS_GRAPHICS_VIDPN_SOURCE_IN_USE
		ModeChanged,                  // DXGI_STATUS_MODE_CHANGED
		ModeChangeInProgress,         // DXGI_STATUS_MODE_CHANGE_IN_PROGRESS
		DdaWasStillDrawing,           // DXGI_STATUS_DDA_WAS_STILL_DRAWING

		// ---------------------------------------------------------------------
		// Generic failures
		// ---------------------------------------------------------------------
		Failed,                       // E_FAIL (generic)
		Unexpected,                   // E_UNEXPECTED
		Aborted,                      // E_ABORT
		AccessDenied,                 // E_ACCESSDENIED
		InvalidArgument,              // E_INVALIDARG
		InvalidNativeHandle,          // E_HANDLE / HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE)
		InvalidNativePointer,         // E_POINTER
		NoInterface,                  // E_NOINTERFACE
		NotImplemented,               // E_NOTIMPL
		OutOfMemory,                  // E_OUTOFMEMORY

		// ---------------------------------------------------------------------
		// DXGI / D3D12 call correctness & capability
		// ---------------------------------------------------------------------
		InvalidCall,                  // DXGI_ERROR_INVALID_CALL
		Unsupported,                  // DXGI_ERROR_UNSUPPORTED
		SdkComponentMissing,          // DXGI_ERROR_SDK_COMPONENT_MISSING
		DynamicCodePolicyViolation,   // DXGI_ERROR_DYNAMIC_CODE_POLICY_VIOLATION

		// ---------------------------------------------------------------------
		// Existence / sizing / uniqueness
		// ---------------------------------------------------------------------
		NotFound,                     // DXGI_ERROR_NOT_FOUND
		MoreData,                     // DXGI_ERROR_MORE_DATA
		AlreadyExists,                // DXGI_ERROR_ALREADY_EXISTS
		NameAlreadyExists,            // DXGI_ERROR_NAME_ALREADY_EXISTS

		// ---------------------------------------------------------------------
		// Device / driver loss (important for recovery decisions)
		// ---------------------------------------------------------------------
		DeviceLost,                   // umbrella 
		DeviceRemoved,                // DXGI_ERROR_DEVICE_REMOVED
		DeviceHung,                   // DXGI_ERROR_DEVICE_HUNG
		DeviceReset,                  // DXGI_ERROR_DEVICE_RESET
		DriverInternalError,          // DXGI_ERROR_DRIVER_INTERNAL_ERROR

		// ---------------------------------------------------------------------
		// "Try again later" / synchronization
		// ---------------------------------------------------------------------
		StillDrawing,                 // DXGI_ERROR_WAS_STILL_DRAWING
		WaitTimeout,                  // DXGI_ERROR_WAIT_TIMEOUT (+ WAIT_TIMEOUT from Win32 waits)

		// ---------------------------------------------------------------------
		// Presentation / session / output lifetime
		// ---------------------------------------------------------------------
		NotCurrent,                   // DXGI_ERROR_NOT_CURRENT
		ModeChangeBlocked,            // DXGI_ERROR_MODE_CHANGE_IN_PROGRESS (retry later)
		SessionDisconnected,          // DXGI_ERROR_SESSION_DISCONNECTED
		RemoteClientDisconnected,     // DXGI_ERROR_REMOTE_CLIENT_DISCONNECTED
		RestrictToOutputStale,        // DXGI_ERROR_RESTRICT_TO_OUTPUT_STALE
		NonCompositedUi,              // DXGI_ERROR_NON_COMPOSITED_UI
		PresentationLost,             // PRESENTATION_ERROR_LOST
		SetDisplayModeRequired,       // DXGI_ERROR_SETDISPLAYMODE_REQUIRED
		FrameStatisticsDisjoint,      // DXGI_ERROR_FRAME_STATISTICS_DISJOINT

		// ---------------------------------------------------------------------
		// Sharing / keyed mutex / global counters
		// ---------------------------------------------------------------------
		AccessLost,                   // DXGI_ERROR_ACCESS_LOST
		NonExclusive,                 // DXGI_ERROR_NONEXCLUSIVE

		// ---------------------------------------------------------------------
		// Content protection / protected memory
		// ---------------------------------------------------------------------
		CannotProtectContent,         // DXGI_ERROR_CANNOT_PROTECT_CONTENT
		HwProtectionOutOfMemory,      // DXGI_ERROR_HW_PROTECTION_OUTOFMEMORY

		// ---------------------------------------------------------------------
		// Shader cache
		// ---------------------------------------------------------------------
		CacheCorrupt,                 // DXGI_ERROR_CACHE_CORRUPT
		CacheFull,                    // DXGI_ERROR_CACHE_FULL
		CacheHashCollision,           // DXGI_ERROR_CACHE_HASH_COLLISION

		// ---------------------------------------------------------------------
		// D3D12-specific "configuration mismatch" errors
		// ---------------------------------------------------------------------
		AdapterNotFound,              // D3D12_ERROR_ADAPTER_NOT_FOUND
		DriverVersionMismatch,        // D3D12_ERROR_DRIVER_VERSION_MISMATCH
		InvalidRedistributable,       // D3D12_ERROR_INVALID_REDIST

		// ---------------------------------------------------------------------
		// Rare
		// ---------------------------------------------------------------------
		MpoUnpinned,                  // DXGI_ERROR_MPO_UNPINNED
		RemoteOutOfMemory,            // DXGI_ERROR_REMOTE_OUTOFMEMORY

		// ---------------------------------------------------------------------
		// Non-DXGI Win32 errors
		// (shader loading/includes, file mapping, waits, etc.)
		// ---------------------------------------------------------------------
		FileNotFound,                 // HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)
		PathNotFound,                 // HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)
		InvalidData,                  // HRESULT_FROM_WIN32(ERROR_INVALID_DATA)
		DiskFull,                     // HRESULT_FROM_WIN32(ERROR_DISK_FULL)
		SharingViolation,             // HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION)
	};

	constexpr bool IsOk(Result r) noexcept
	{
		switch (r)
		{
		case Result::Ok:
		case Result::False:
		case Result::PresentOccluded:
		case Result::PresentClipped:
		case Result::PresentUnoccluded:
		case Result::PresentRequired:
		case Result::NoRedirection:
		case Result::NoDesktopAccess:
		case Result::VidPnSourceInUse:
		case Result::ModeChanged:
		case Result::ModeChangeInProgress:
		case Result::DdaWasStillDrawing:
			return true;

		default:
			return false;
		}
	}

	struct DebugInstrumentationCreateInfo {
		bool enableRuntimeInstrumentation = false;
		bool enableSynchronousRecording = false;
		bool enableTexelAddressing = true;
	};

	struct DebugInstrumentationCapabilities {
		bool backendBuildEnabled = false;
		bool installSupported = false;
		bool globalInstrumentationSupported = false;
		bool shaderInstrumentationSupported = false;
		bool pipelineInstrumentationSupported = false;
		bool synchronousRecordingSupported = false;
		uint32_t featureCount = 0;
	};

	struct DebugInstrumentationState {
		bool requested = false;
		bool active = false;
		bool synchronousRecording = false;
		bool texelAddressingEnabled = false;
		uint64_t globalFeatureMask = 0;
	};

	enum class DebugInstrumentationPipelineKind : uint32_t {
		Unknown = 0,
		Graphics = 1,
		Compute = 2,
		StateObject = 3,
	};

	struct DebugInstrumentationFeature {
		uint64_t featureBit = 0;
		char name[64]{};
		char description[192]{};
	};

	struct DebugInstrumentationPipeline {
		uint64_t pipelineUid = 0;
		uint64_t explicitFeatureMask = 0;
		DebugInstrumentationPipelineKind kind = DebugInstrumentationPipelineKind::Unknown;
		bool active = false;
		bool instrumented = false;
		bool explicitlyInstrumented = false;
		char label[128]{};
		char lastPassName[128]{};
	};

	struct DebugInstrumentationPipelineUsage {
		uint64_t pipelineUid = 0;
		char techniquePath[192]{};
		char passName[128]{};
	};

	struct DebugInstrumentationDiagnostic {
		DebugInstrumentationDiagnosticSeverity severity = DebugInstrumentationDiagnosticSeverity::Info;
		char message[256]{};
	};

	struct DebugInstrumentationIssue {
		DebugInstrumentationDiagnosticSeverity severity = DebugInstrumentationDiagnosticSeverity::Info;
		DebugInstrumentationIssueType type = DebugInstrumentationIssueType::Pipeline;
		uint64_t objectUid = 0;
		uint64_t parentPipelineUid = 0;
		char label[128]{};
		char path[260]{};
		char message[256]{};
	};

	constexpr const char* ResultName(Result r) noexcept
	{
		switch (r)
		{
		case Result::Ok: return "Ok";
		case Result::False: return "False";
		case Result::Unknown: return "Unknown";
		case Result::PresentOccluded: return "PresentOccluded";
		case Result::PresentClipped: return "PresentClipped";
		case Result::PresentUnoccluded: return "PresentUnoccluded";
		case Result::PresentRequired: return "PresentRequired";
		case Result::NoRedirection: return "NoRedirection";
		case Result::NoDesktopAccess: return "NoDesktopAccess";
		case Result::VidPnSourceInUse: return "VidPnSourceInUse";
		case Result::ModeChanged: return "ModeChanged";
		case Result::ModeChangeInProgress: return "ModeChangeInProgress";
		case Result::DdaWasStillDrawing: return "DdaWasStillDrawing";
		case Result::Failed: return "Failed";
		case Result::Unexpected: return "Unexpected";
		case Result::Aborted: return "Aborted";
		case Result::AccessDenied: return "AccessDenied";
		case Result::InvalidArgument: return "InvalidArgument";
		case Result::InvalidNativeHandle: return "InvalidNativeHandle";
		case Result::InvalidNativePointer: return "InvalidNativePointer";
		case Result::NoInterface: return "NoInterface";
		case Result::NotImplemented: return "NotImplemented";
		case Result::OutOfMemory: return "OutOfMemory";
		case Result::InvalidCall: return "InvalidCall";
		case Result::Unsupported: return "Unsupported";
		case Result::SdkComponentMissing: return "SdkComponentMissing";
		case Result::DynamicCodePolicyViolation: return "DynamicCodePolicyViolation";
		case Result::NotFound: return "NotFound";
		case Result::MoreData: return "MoreData";
		case Result::AlreadyExists: return "AlreadyExists";
		case Result::NameAlreadyExists: return "NameAlreadyExists";
		case Result::DeviceLost: return "DeviceLost";
		case Result::DeviceRemoved: return "DeviceRemoved";
		case Result::DeviceHung: return "DeviceHung";
		case Result::DeviceReset: return "DeviceReset";
		case Result::DriverInternalError: return "DriverInternalError";
		case Result::StillDrawing: return "StillDrawing";
		case Result::WaitTimeout: return "WaitTimeout";
		case Result::NotCurrent: return "NotCurrent";
		case Result::ModeChangeBlocked: return "ModeChangeBlocked";
		case Result::SessionDisconnected: return "SessionDisconnected";
		case Result::RemoteClientDisconnected: return "RemoteClientDisconnected";
		case Result::RestrictToOutputStale: return "RestrictToOutputStale";
		case Result::NonCompositedUi: return "NonCompositedUi";
		case Result::PresentationLost: return "PresentationLost";
		case Result::SetDisplayModeRequired: return "SetDisplayModeRequired";
		case Result::FrameStatisticsDisjoint: return "FrameStatisticsDisjoint";
		case Result::AccessLost: return "AccessLost";
		case Result::NonExclusive: return "NonExclusive";
		case Result::CannotProtectContent: return "CannotProtectContent";
		case Result::HwProtectionOutOfMemory: return "HwProtectionOutOfMemory";
		case Result::CacheCorrupt: return "CacheCorrupt";
		case Result::CacheFull: return "CacheFull";
		case Result::CacheHashCollision: return "CacheHashCollision";
		case Result::AdapterNotFound: return "AdapterNotFound";
		case Result::DriverVersionMismatch: return "DriverVersionMismatch";
		case Result::InvalidRedistributable: return "InvalidRedistributable";
		case Result::MpoUnpinned: return "MpoUnpinned";
		case Result::RemoteOutOfMemory: return "RemoteOutOfMemory";
		case Result::FileNotFound: return "FileNotFound";
		case Result::PathNotFound: return "PathNotFound";
		case Result::InvalidData: return "InvalidData";
		case Result::DiskFull: return "DiskFull";
		case Result::SharingViolation: return "SharingViolation";
		default: return "<unknown>";
		}
	}

	constexpr bool Failed(Result r) noexcept { return !IsOk(r); }


	template<typename T>
	struct Span {
		constexpr Span() noexcept = default;
		constexpr Span(const T* d, uint32_t s) noexcept
			: data(d), size(s) {
		}
		template<size_t N>
		constexpr Span(const T (&d)[N]) noexcept
			: data(d), size(static_cast<uint32_t>(N)) {
		}
		constexpr Span(const T* d) noexcept
			: data(d), size(d ? 1 : 0) {
		}
		const T* data{};
		uint32_t size{};
		const T* begin() const noexcept { return data; }
		const T* end()   const noexcept { return data + size; }
		const T& operator[](size_t index) const noexcept {
			return data[index];
		}
	};

	// ---------------- Formats & resource descriptors (trimmed) ----------------

	enum class Format : uint32_t {
		Unknown,
		R32G32B32A32_Typeless, R32G32B32A32_Float, R32G32B32A32_UInt, R32G32B32A32_SInt,
		R32G32B32_Typeless, R32G32B32_Float, R32G32B32_UInt, R32G32B32_SInt,
		R16G16B16A16_Typeless, R16G16B16A16_Float, R16G16B16A16_UNorm, R16G16B16A16_UInt, R16G16B16A16_SNorm, R16G16B16A16_SInt,
		R32G32_Typeless, R32G32_Float, R32G32_UInt, R32G32_SInt,
		R10G10B10A2_Typeless, R10G10B10A2_UNorm, R10G10B10A2_UInt,
		R11G11B10_Float,
		R8G8B8A8_Typeless, R8G8B8A8_UNorm, R8G8B8A8_UNorm_sRGB, R8G8B8A8_UInt, R8G8B8A8_SNorm, R8G8B8A8_SInt,
		R16G16_Typeless, R16G16_Float, R16G16_UNorm, R16G16_UInt, R16G16_SNorm, R16G16_SInt,
		R32_Typeless, D32_Float, R32_Float, R32_UInt, R32_SInt,
		R8G8_Typeless, R8G8_UNorm, R8G8_UInt, R8G8_SNorm, R8G8_SInt,
		R16_Typeless, R16_Float, R16_UNorm, R16_UInt, R16_SNorm, R16_SInt,
		R8_Typeless, R8_UNorm, R8_UInt, R8_SNorm, R8_SInt,
		BC1_Typeless, BC1_UNorm, BC1_UNorm_sRGB,
		BC2_Typeless, BC2_UNorm, BC2_UNorm_sRGB,
		BC3_Typeless, BC3_UNorm, BC3_UNorm_sRGB,
		BC4_Typeless, BC4_UNorm, BC4_SNorm,
		BC5_Typeless, BC5_UNorm, BC5_SNorm,
		B8G8R8A8_Typeless, B8G8R8A8_UNorm, B8G8R8A8_UNorm_sRGB,
		BC6H_Typeless, BC6H_UF16, BC6H_SF16,
		BC7_Typeless, BC7_UNorm, BC7_UNorm_sRGB,
		// Depth-stencil (appended: values above are ABI). The typeless and R*_X* forms name the same
		// resource for creation and depth-aspect shader reads, as in DXGI.
		R24G8_Typeless, D24_UNorm_S8_UInt, R24_UNorm_X8_Typeless,
		R32G8X24_Typeless, D32_Float_S8X24_UInt, R32_Float_X8X24_Typeless,
		D16_UNorm,
		// Four bytes whose fourth is unused (appended): sampled with alpha one, as in DXGI. The Vulkan backend views them as
		// B8G8R8A8 with the alpha swizzled to one.
		B8G8R8X8_Typeless, B8G8R8X8_UNorm, B8G8R8X8_UNorm_sRGB,
		// One byte of alpha (appended): DXGI's A8_UNORM, Vulkan's VK_FORMAT_A8_UNORM_KHR (VK_KHR_maintenance5).
		A8_UNorm,
		// Packed colour (appended), the first channel named in the lowest bits, as in DXGI. Sampled in every backend. Vulkan stores
		// B4G4R4A4 in the packing all its devices sample, with a swizzle.
		B5G6R5_UNorm, B5G5R5A1_UNorm, B4G4R4A4_UNorm,
		R9G9B9E5_SharedExp,
	};
	// The last value: a loop or a table over the formats ends here.
	inline constexpr Format kLastFormat = Format::R9G9B9E5_SharedExp;

	constexpr uint32_t FormatByteSize(Format f) noexcept {
		switch (f) {
			// 16 bytes (4 x 32-bit)
		case Format::R32G32B32A32_Typeless: case Format::R32G32B32A32_Float:
		case Format::R32G32B32A32_UInt:     case Format::R32G32B32A32_SInt: return 16;

			// 12 bytes (3 x 32-bit)
		case Format::R32G32B32_Typeless: case Format::R32G32B32_Float:
		case Format::R32G32B32_UInt:    case Format::R32G32B32_SInt:        return 12;

			// 8 bytes (4 x 16-bit OR 2 x 32-bit)
		case Format::R16G16B16A16_Typeless: case Format::R16G16B16A16_Float:
		case Format::R16G16B16A16_UNorm:    case Format::R16G16B16A16_UInt:
		case Format::R16G16B16A16_SNorm:    case Format::R16G16B16A16_SInt: return 8;

		case Format::R32G32_Typeless: case Format::R32G32_Float:
		case Format::R32G32_UInt:     case Format::R32G32_SInt:             return 8;

			// 4 bytes (special packed 10:10:10:2, 11:11:10, 4 x 8-bit, single 32-bit)
		case Format::R10G10B10A2_Typeless: case Format::R10G10B10A2_UNorm:
		case Format::R10G10B10A2_UInt:                                          return 4;

		case Format::R11G11B10_Float: case Format::R9G9B9E5_SharedExp:          return 4;

		case Format::R8G8B8A8_Typeless: case Format::R8G8B8A8_UNorm:
		case Format::R8G8B8A8_UNorm_sRGB: case Format::R8G8B8A8_UInt:
		case Format::R8G8B8A8_SNorm:  case Format::R8G8B8A8_SInt:               return 4;

		case Format::R16G16_Typeless: case Format::R16G16_Float:
		case Format::R16G16_UNorm:    case Format::R16G16_UInt:
		case Format::R16G16_SNorm:    case Format::R16G16_SInt:                  return 4;

		case Format::R32_Typeless: case Format::D32_Float:
		case Format::R32_Float:    case Format::R32_UInt:
		case Format::R32_SInt:                                                     return 4;

		case Format::B8G8R8A8_Typeless: case Format::B8G8R8A8_UNorm:
		case Format::B8G8R8A8_UNorm_sRGB:                                          return 4;
		case Format::B8G8R8X8_Typeless: case Format::B8G8R8X8_UNorm:
		case Format::B8G8R8X8_UNorm_sRGB:                                          return 4;

		case Format::R24G8_Typeless: case Format::D24_UNorm_S8_UInt:
		case Format::R24_UNorm_X8_Typeless:                                        return 4;
		case Format::R32G8X24_Typeless: case Format::D32_Float_S8X24_UInt:
		case Format::R32_Float_X8X24_Typeless:                                     return 8;
		case Format::D16_UNorm:                                                    return 2;

			// 2 bytes (2 x 8-bit OR single 16-bit)
		case Format::R8G8_Typeless: case Format::R8G8_UNorm:
		case Format::R8G8_UInt:     case Format::R8G8_SNorm:
		case Format::R8G8_SInt:                                                     return 2;

		case Format::R16_Typeless: case Format::R16_Float:
		case Format::R16_UNorm:    case Format::R16_UInt:
		case Format::R16_SNorm:    case Format::R16_SInt:                           return 2;
		case Format::B5G6R5_UNorm: case Format::B5G5R5A1_UNorm:
		case Format::B4G4R4A4_UNorm:                                                return 2;

			// 1 byte
		case Format::R8_Typeless:  case Format::R8_UNorm:
		case Format::R8_UInt:      case Format::R8_SNorm:
		case Format::R8_SInt:  case Format::A8_UNorm:                             return 1;

			// Block-compressed formats: return 0 here (use GetBlockInfo for textures)
		case Format::BC1_Typeless: case Format::BC1_UNorm: case Format::BC1_UNorm_sRGB:
		case Format::BC2_Typeless: case Format::BC2_UNorm: case Format::BC2_UNorm_sRGB:
		case Format::BC3_Typeless: case Format::BC3_UNorm: case Format::BC3_UNorm_sRGB:
		case Format::BC4_Typeless: case Format::BC4_UNorm: case Format::BC4_SNorm:
		case Format::BC5_Typeless: case Format::BC5_UNorm: case Format::BC5_SNorm:
		case Format::BC6H_Typeless: case Format::BC6H_UF16: case Format::BC6H_SF16:
		case Format::BC7_Typeless:  case Format::BC7_UNorm: case Format::BC7_UNorm_sRGB:
			return 0;

		case Format::Unknown: default: return 0;
		}
	}

	struct BlockInfo {
		uint32_t blockWidth;     // usually 4
		uint32_t blockHeight;    // usually 4
		uint32_t bytesPerBlock;  // 8 or 16
		bool     isCompressed;
	};

	/// Returns block geometry and bytes for compressed formats.
	/// For uncompressed, returns {1,1, FormatByteSize(f), false}.
	constexpr BlockInfo GetBlockInfo(Format f) noexcept {
		switch (f) {
			// 8 bytes per 4x4
		case Format::BC1_Typeless: case Format::BC1_UNorm: case Format::BC1_UNorm_sRGB:
		case Format::BC4_Typeless: case Format::BC4_UNorm: case Format::BC4_SNorm:
			return { 4, 4, 8, true };

			// 16 bytes per 4x4
		case Format::BC2_Typeless: case Format::BC2_UNorm: case Format::BC2_UNorm_sRGB:
		case Format::BC3_Typeless: case Format::BC3_UNorm: case Format::BC3_UNorm_sRGB:
		case Format::BC5_Typeless: case Format::BC5_UNorm: case Format::BC5_SNorm:
		case Format::BC6H_Typeless: case Format::BC6H_UF16: case Format::BC6H_SF16:
		case Format::BC7_Typeless:  case Format::BC7_UNorm: case Format::BC7_UNorm_sRGB:
			return { 4, 4, 16, true };

		default:
			// Not compressed: single texel 'element size'
			return { 1, 1, FormatByteSize(f), false };
		}
	}

	enum class ViewKind : uint32_t { SRV, UAV, RTV, DSV };
	struct TextureSubresourceRange {
		uint32_t baseMip = 0, mipCount = 1;
		uint32_t baseLayer = 0, layerCount = 1;
		uint32_t basePlane = 0, planeCount = 1;
	};
	struct ViewDesc { ViewKind kind = ViewKind::SRV; ResourceHandle texture{}; TextureSubresourceRange range{}; Format formatOverride = Format::Unknown; };

	enum class Filter : uint8_t { Nearest, Linear };
	enum class MipFilter : uint8_t {
		None,
		Nearest,
		Linear
	};
	enum class AddressMode : uint8_t { Wrap, Mirror, Clamp, Border, MirrorOnce };
	enum class CompareOp : uint8_t {
		Never, Less, Equal, LessEqual, Greater, NotEqual, GreaterEqual, Always
	};
	enum class ReductionMode : uint8_t { Standard, Comparison, Min, Max };

	// Border presets are guaranteed portable across APIs.
	// If we want arbitrary float[4] border on Vulkan, we'll
	// need VK_EXT_custom_border_color
	enum class BorderPreset : uint8_t {
		TransparentBlack, OpaqueBlack, OpaqueWhite, Custom // 'Custom' uses borderColor[]
	};

	struct SamplerDesc {
		// Filtering
		Filter   minFilter{ Filter::Linear };
		Filter   magFilter{ Filter::Linear };
		MipFilter mipFilter{ MipFilter::Linear };

		// Addressing
		AddressMode addressU{ AddressMode::Clamp };
		AddressMode addressV{ AddressMode::Clamp };
		AddressMode addressW{ AddressMode::Clamp };

		// Mip LODs
		float mipLodBias{ 0.f };
		float minLod{ 0.f };
		float maxLod{ (std::numeric_limits<float>::max)() };

		// Anisotropy
		uint32_t maxAnisotropy{ 1 }; // >1 enables anisotropy (clamped to device limit)

		// Comparison / reduction
		bool       compareEnable{ false };
		CompareOp  compareOp{ CompareOp::Always };
		ReductionMode reduction{ ReductionMode::Standard }; // Min/Max map to min/max reduction filters

		// Border color
		BorderPreset borderPreset{ BorderPreset::TransparentBlack };
		float borderColor[4]{ 0.f, 0.f, 0.f, 0.f }; // used when preset==Custom

		// Vulkan-only; DX12 always uses normalized coords
		bool unnormalizedCoordinates{ false };
	};

	enum class IndirectArgKind : uint32_t {
		Draw,           // D3D12_INDIRECT_ARGUMENT_TYPE_DRAW
		DrawIndexed,    // D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED
		Dispatch,       // D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH
		VertexBuffer,   // D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW
		IndexBuffer,    // D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW
		Constant,       // D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT
		ConstantBuffer, // D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW
		ShaderResource, // D3D12_INDIRECT_ARGUMENT_TYPE_SHADER_RESOURCE_VIEW
		UnorderedAccess,// D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW
		DispatchRays,  // DXR: D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_RAYS
		DispatchMesh,  // Mesh shaders: D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH
		IncrementingConstant, // D3D12_INDIRECT_ARGUMENT_TYPE_INCREMENTING_CONSTANT
		PipelineIndex,  // uint32 index into CommandSignatureDesc::pipelineSet; must be the first argument.
		                // Vulkan only (VK_INDIRECT_COMMANDS_TOKEN_TYPE_EXECUTION_SET_EXT); no D3D12 equivalent.
	};

	struct IndirectArg {
		IndirectArgKind kind{};
		union {
			struct { uint32_t slot; } vertexBuffer; // for VertexBuffer
			struct { uint32_t rootIndex; uint32_t destOffset32; uint32_t num32; } rootConstants; // RootConstants
			struct { uint32_t set; uint32_t binding; } constantBuffer; // for ConstantBuffer: a buffer of a PushAddress range of the layout
			// others need no extra fields
		} u{};
	};

	enum class ShaderStage : uint32_t {
		Vertex = 1,
		Pixel = 2,
		Compute = 4,
		Mesh = 8,
		Task = 16,
		RayGen = 32,
		Miss = 64,
		ClosestHit = 128,
		AnyHit = 256,
		Intersection = 512,
		Callable = 1024,
		AllGraphics = Vertex | Pixel | Mesh | Task,
		AllRayTracing = RayGen | Miss | ClosestHit | AnyHit | Intersection | Callable,
		All = 0xFFFFFFFFu
	};

	// Where the descriptors of a LayoutBindingRange come from. The Indirect sources read, per binding,
	// a heap index or a constant buffer address from a record in GPU memory whose device address sits
	// in push data, so one pushed address can supply every binding of a draw (and an indirect command
	// stream can change it per command). Vulkan only (VK_EXT_descriptor_heap mappings); D3D12 rejects
	// them. Supported where IndirectCommandsFeatureInfo::indirectBindings is set.
	// PushIndex is supported on both backends, for constant buffer ranges only (samplers = true fails
	// CreatePipelineLayout with InvalidArgument; on Vulkan the range maps uniform buffers only).
	// D3D12: each PushIndex range is a root descriptor table of `count` CBVs (registers binding.., space
	// set, the range's visibility), placed after every root constant parameter, so it costs one root
	// DWORD. The command list sets the table whenever PushConstants writes the named dword, and again
	// after SetDescriptorHeaps, BindLayout and an ExecuteIndirect that sets root constants. The slot is
	// pass-wide: a command signature must not write the named dword (CreateCommandSignature fails with
	// InvalidArgument when one of its Constant arguments covers it). The table's descriptors must stay
	// unchanged while a command list that uses them executes (DATA_STATIC_WHILE_SET_AT_EXECUTE).
	// Vulkan: the descriptor-heap model maps it to VK_DESCRIPTOR_MAPPING_SOURCE_HEAP_WITH_PUSH_INDEX_EXT.
	// The descriptor-sets model on a device with VK_KHR_push_descriptor binds each constant buffer as a
	// real uniform buffer of a push descriptor set (set 2, one binding per constant buffer). The list
	// pushes it from the slots before the next draw or dispatch after the triggers above (and after
	// ExecuteCommands), and skips a push of unchanged slots. The descriptors are read at record time, so
	// they must be written before then (as D3D12's static descriptors). A layout past the uniform buffer
	// limits and a device without push descriptors fall back to the lowering below
	// (rhi::vulkan::BoundUniformBuffers tells which). The descriptor-buffer model (and the fallback)
	// lowers it like a heap-indexed constant buffer whose index is read from push data (or from the
	// spill image when that dword is spilled).
	// A PushIndex range of shader resource views (LayoutBindingRange::shaderResources) is D3D12 only. Vulkan
	// fails CreatePipelineLayout with Unsupported. Its table is set like the others, but its descriptors are
	// read when a submission starts: they may be written again (Device::CopyShaderResourceViews) between two
	// submissions of one recorded list, and must not change while a submission that uses them may still run.
	// The data they view may change at any time a barrier orders (both flags are VOLATILE).
	// PushAddress on D3D12: each buffer of the range is a root constant buffer view (two root DWORDs), placed after the tables.
	// The command list sets it whenever PushConstants writes either dword of a non-zero address, and again after BindLayout and
	// after an ExecuteIndirect whose signature sets it (IndirectArgKind::ConstantBuffer). An address must be a multiple of 256,
	// and the data must stay unchanged from the time it is set until the draws that read it are done.
	// How an indirect command changes a PushAddress buffer differs. D3D12: with an IndirectArgKind::ConstantBuffer argument;
	// CreateCommandSignature fails with InvalidArgument when a Constant argument covers a dword of the address. Vulkan: with a
	// Constant argument over the address; a ConstantBuffer argument is Unsupported.
	enum class LayoutRangeSource : uint32_t {
		HeapSlot,         // binding b reads descriptor heap slot b
		IndirectIndex,    // binding (binding + i) reads the heap slot whose index (uint32) is at record + recordOffset + 4 * i;
		                  // samplers ranges (samplers = true) index the sampler heap
		IndirectAddress,  // constant buffer (binding + i) reads the buffer whose device address (uint64) is at record + recordOffset + 8 * i
		PushAddress,      // constant buffer (binding + i) reads the buffer whose device address (uint64) is push data itself: dwords
		                  // addressOffset32 + 2 * i of push constant range addressRootIndex (no record)
		PushIndex,        // constant buffer (binding + i) reads heap slot (S + recordOffset + i), where S is the uint32 at dword
		                  // addressOffset32 of push constant range addressRootIndex; recordOffset is a slot count here, so
		                  // several ranges can share one pushed index
	};

	struct LayoutBindingRange {
		uint32_t set = 0, binding = 0, count = 1;
		bool readOnly = true;
		ShaderStage visibility = ShaderStage::All;
		LayoutRangeSource source = LayoutRangeSource::HeapSlot;
		// Indirect sources: the record's device address is the uint64 at dword addressOffset32 of push
		// constant range addressRootIndex (a RootConstants32 range of this layout). PushAddress: the first buffer's.
		// PushIndex: the uint32 heap slot at that dword.
		uint32_t addressRootIndex = 0;
		uint32_t addressOffset32 = 0;
		uint32_t recordOffset = 0;  // bytes; PushIndex: a slot count added to the pushed slot
		bool samplers = false;      // IndirectIndex: the range holds samplers
		bool shaderResources = false;  // PushIndex: the range holds shader resource views (registers t). D3D12 only
	};

	enum class PushConstantRangeType : uint32_t {
		RootConstants32,
		EmulatedRootConstants,
	};

	struct PushConstantRangeDesc {
		ShaderStage visibility = ShaderStage::All;
		uint32_t num32BitValues = 0;
		uint32_t set = 0;            // maps to RegisterSpace on DX12 (ignored on Vulkan)
		uint32_t binding = 0;        // maps to ShaderRegister on DX12 (ignored on Vulkan)
		PushConstantRangeType type = PushConstantRangeType::RootConstants32;
		// Every word is a CBV/SRV/UAV heap index or zero. Only the D3D12 kept list check (BASICRHI_KEPT_LIST_CHECK) reads it: it notes
		// the heap slots of these words alone, because a range that mixes indices with other data (byte offsets, counts) cannot be told apart.
		bool descriptorIndices = false;
	};

	struct StaticSamplerDesc {
		// A border colour of BorderPreset::Custom must equal one of the other presets when an address mode is Border: CreatePipelineLayout
		// fails with Unsupported otherwise.
		SamplerDesc sampler;
		ShaderStage visibility = ShaderStage::All;
		uint32_t set = 0;            // DX12 RegisterSpace / Vulkan set index
		uint32_t binding = 0;        // DX12 ShaderRegister / Vulkan binding
		uint32_t arrayCount = 1;     // the sampler at `arrayCount` elements: DX12 registers from ShaderRegister on / the Vulkan binding's array
	};

	enum PipelineLayoutFlags : uint32_t { PF_None = 0, PF_AllowInputAssembler = 1 << 0 }; // only for graphics pipelines

	struct PipelineLayoutDesc {
		Span<LayoutBindingRange> ranges{};
		Span<PushConstantRangeDesc> pushConstants{};
		Span<StaticSamplerDesc> staticSamplers{};
		PipelineLayoutFlags flags;
	};

	struct CommandSignatureDesc {
		Span<IndirectArg> args;
		uint32_t byteStride = 0; // sizeof(struct in argument buffer)
		// Required when args contain PipelineIndex: the set the index selects from. ExecuteIndirect then
		// binds the set's pipelines itself; the command list's bound pipeline is replaced by the set's
		// initial pipeline.
		IndirectPipelineSetHandle pipelineSet{};
		// The commands may be processed and executed in any order (Vulkan: the layout's UNORDERED_SEQUENCES usage), which
		// lets the implementation generate them in parallel. Only for streams whose result does not depend on draw order.
		bool unorderedSequences = false;
		// Every ExecuteIndirect of this signature is preprocessed first, by CommandList::PreprocessIndirect in the same list
		// (Vulkan: the layout's EXPLICIT_PREPROCESS usage; an execution without its preprocess is an error). No effect on
		// D3D12, whose driver preprocesses inside ExecuteIndirect.
		bool explicitPreprocess = false;
	};

	// A table of pipelines an indirect command stream selects from per command (Vulkan indirect
	// execution set). Every pipeline must be created with PipelineFlags_IndirectBindable, use the same
	// pipeline layout and shader stages, and be compatible with the initial pipeline.
	struct IndirectPipelineSetDesc {
		PipelineHandle initialPipeline{};  // placed at index 0
		uint32_t maxPipelineCount = 0;
	};

	enum class DescriptorHeapType : uint32_t { CbvSrvUav, Sampler, RTV, DSV };

	struct DescriptorHeapDesc {
		DescriptorHeapType type;      // CbvSrvUav, Sampler, RTV, DSV
		uint32_t           capacity;  // NumDescriptors
		bool               shaderVisible;
		const char* debugName{ nullptr };
	};

	struct DescriptorSlot {
		DescriptorSlot() = default;
		DescriptorSlot(DescriptorHeapHandle h, uint32_t i) : heap(h), index(i) {}
		DescriptorHeapHandle heap{};
		uint32_t index{};
	};

	enum class UavDim : uint32_t {
		Undefined,
		Buffer,
		Texture1D,
		Texture1DArray,
		Texture2D,
		Texture2DArray,
		Texture2DMS,
		Texture2DMSArray,
		Texture3D
	};

	enum class RtvDim : uint32_t {
		Undefined,
		Buffer,
		Texture1D,
		Texture1DArray,
		Texture2D,
		Texture2DArray,
		Texture2DMS,
		Texture2DMSArray,
		Texture3D
	};

	enum class DsvDim : uint32_t {
		Undefined,
		Texture1D,
		Texture1DArray,
		Texture2D,
		Texture2DArray,
		Texture2DMS,
		Texture2DMSArray
	};

	enum class BufferViewKind : uint32_t { Raw, Structured, Typed };

	enum class SrvDim : uint32_t {
		Undefined,
		Buffer,
		Texture1D, Texture1DArray,
		Texture2D, Texture2DArray,
		Texture2DMS, Texture2DMSArray,
		Texture3D,
		TextureCube, TextureCubeArray,
		AccelerationStruct, // DXR TLAS/BLAS SRV (VK_KHR_acceleration_structure)
	};

	// 0 => use API default (DX12_DEFAULT_SHADER_4_COMPONENT_MAPPING / RGBA identity in VK)
	using ComponentMapping = uint32_t;

	struct GpuBufferAddress {
		ResourceHandle buffer{};
		uint64_t offset{ 0 };
	};

	// A shader's way to a buffer (rhi_shader_abi.h): the heap slot of the buffer's raw SRV (its raw UAV is the
	// slot after it) and a byte offset into the buffer. View slot 0 names no buffer.
	struct BufferViewRef {
		uint32_t viewSlot{ 0 };
		uint32_t byteOffset{ 0 };
		explicit operator bool() const noexcept { return viewSlot != 0; }
		bool operator==(const BufferViewRef&) const noexcept = default;
	};

	// Where buffer view ref pairs go (Device::SetBufferViewRefSlots): two adjacent slots of the client's shader-visible resource heap
	// per buffer, from the client's own slot allocator. The device writes the pair's descriptors into those slots and never touches
	// any other slot.
	struct BufferViewRefSlotSource {
		void* user = nullptr;
		// Two adjacent free slots: the first, or 0 when the heap has none left. Slot 0 is never a pair. Any thread, under no device lock.
		uint32_t(*allocatePair)(void* user) noexcept = nullptr;
		// Gives back a pair allocatePair handed out. The GPU work that may read it is done, so the slots may be reused at once.
		// Any thread, under no device lock.
		void(*releasePair)(void* user, uint32_t firstSlot) noexcept = nullptr;
	};

	struct SrvDesc {
		SrvDim	dimension{ SrvDim::Undefined };
		Format	formatOverride{ Format::Unknown }; // textures + typed buffers
		ComponentMapping componentMapping{ 0 };          // optional, 0 = default

		union {
			struct { // ===== Buffer SRV =====
				BufferViewKind kind{ BufferViewKind::Raw }; // Raw/Structured/Typed
				// RAW: firstElement in 32-bit units; TYPED/STRUCTURED: in elements
				uint64_t firstElement{ 0 };
				uint32_t numElements{ 0 };
				uint32_t structureByteStride{ 0 }; // Structured only
				// typed format comes from formatOverride
			} buffer;

			struct { // ===== TEX1D =====
				uint32_t mostDetailedMip{ 0 };
				uint32_t mipLevels{ 0 };
				float    minLodClamp{ 0.0f };
			} tex1D;

			struct { // ===== TEX1D ARRAY =====
				uint32_t mostDetailedMip{ 0 };
				uint32_t mipLevels{ 0 };
				uint32_t firstArraySlice{ 0 };
				uint32_t arraySize{ 0 };
				float    minLodClamp{ 0.0f };
			} tex1DArray;

			struct { // ===== TEX2D =====
				uint32_t mostDetailedMip{ 0 };
				uint32_t mipLevels{ 0 };
				uint32_t planeSlice{ 0 };     // for planar formats; a depth-stencil texture's plane 1 is its stencil (uint)
				float    minLodClamp{ 0.0f };
			} tex2D;

			struct { // ===== TEX2D ARRAY =====
				uint32_t mostDetailedMip{ 0 };
				uint32_t mipLevels{ 0 };
				uint32_t firstArraySlice{ 0 };
				uint32_t arraySize{ 0 };
				uint32_t planeSlice{ 0 };
				float    minLodClamp{ 0.0f };
			} tex2DArray;

			struct { // ===== TEX2DMS =====
				// no fields
			} tex2DMS;

			struct { // ===== TEX2DMS ARRAY =====
				uint32_t firstArraySlice{ 0 };
				uint32_t arraySize{ 0 };
			} tex2DMSArray;

			struct { // ===== TEX3D =====
				uint32_t mostDetailedMip{ 0 };
				uint32_t mipLevels{ 0 };
				float    minLodClamp{ 0.0f };
			} tex3D;

			struct { // ===== CUBE =====
				uint32_t mostDetailedMip{ 0 };
				uint32_t mipLevels{ 0 };
				float    minLodClamp{ 0.0f };
			} cube;

			struct { // ===== CUBE ARRAY =====
				uint32_t mostDetailedMip{ 0 };
				uint32_t mipLevels{ 0 };
				uint32_t first2DArrayFace{ 0 };
				uint32_t numCubes{ 0 }; // arraySize / 6
				float    minLodClamp{ 0.0f };
			} cubeArray;

			struct { // ===== ACCEL STRUCT =====
				AccelerationStructureHandle accelerationStructure{};
				GpuBufferAddress address{};
				uint64_t deviceAddress{ 0 };
				uint64_t sizeBytes{ 0 };
				bool partitioned{ false };
			} accel;
		};
	};

	struct GpuBufferRange {
		ResourceHandle buffer{};
		uint64_t offset{ 0 };
		uint64_t size{ 0 };
	};

	struct GpuBufferStridedRange {
		ResourceHandle buffer{};
		uint64_t offset{ 0 };
		uint64_t size{ 0 };
		uint64_t stride{ 0 };
	};

	enum class RayTracingAccelerationStructureReferenceType : uint32_t { None, Handle, BufferAddress, DeviceAddress };
	struct RayTracingAccelerationStructureReference {
		RayTracingAccelerationStructureReferenceType type{ RayTracingAccelerationStructureReferenceType::None };
		AccelerationStructureHandle handle{};
		GpuBufferAddress address{};
		uint64_t deviceAddress{ 0 };
		uint64_t sizeBytes{ 0 };
		bool partitioned{ false };
	};

	enum class RayTracingAccelerationStructureType : uint32_t { BottomLevel, TopLevel };
	enum class RayTracingAccelerationStructureBuildMode : uint32_t { Build, Update };
	enum class RayTracingGeometryType : uint32_t { Triangles, Aabbs, Instances };
	enum class RayTracingAccelerationStructureCopyMode : uint32_t { Clone, Compact, Serialize, Deserialize };
	enum class RayTracingAccelerationStructureProperty : uint32_t { CompactedSize, SerializationSize, CurrentSize };

	enum RayTracingAccelerationStructureBuildFlags : uint32_t {
		RTASBuild_None = 0,
		RTASBuild_AllowUpdate = 1u << 0,
		RTASBuild_AllowCompaction = 1u << 1,
		RTASBuild_PreferFastTrace = 1u << 2,
		RTASBuild_PreferFastBuild = 1u << 3,
		RTASBuild_MinimizeMemory = 1u << 4,
	};

	enum RayTracingGeometryFlags : uint32_t {
		RTGeometry_None = 0,
		RTGeometry_Opaque = 1u << 0,
		RTGeometry_NoDuplicateAnyHitInvocation = 1u << 1,
	};

	enum RayTracingInstanceFlags : uint32_t {
		RTInstance_None = 0,
		RTInstance_TriangleCullDisable = 1u << 0,
		RTInstance_TriangleFrontCounterClockwise = 1u << 1,
		RTInstance_ForceOpaque = 1u << 2,
		RTInstance_ForceNonOpaque = 1u << 3,
		// Opacity micromaps. Same bits in D3D12 and Vulkan (FORCE_OMM_2_STATE 0x10, DISABLE_OMMS 0x20).
		RTInstance_ForceOpacityMicromap2State = 1u << 4,
		RTInstance_DisableOpacityMicromaps = 1u << 5,
	};

	struct RayTracingTriangleGeometryDesc {
		GpuBufferRange vertexBuffer{};
		uint64_t vertexStride{ 0 };
		Format vertexFormat{ Format::R32G32B32_Float };
		uint32_t vertexCount{ 0 };
		GpuBufferRange indexBuffer{};
		Format indexFormat{ Format::Unknown };
		uint32_t indexCount{ 0 };
		GpuBufferAddress transform3x4Buffer{};
	};

	struct RayTracingAabbGeometryDesc {
		GpuBufferRange aabbBuffer{};
		uint64_t stride{ 24 };
		uint32_t count{ 0 };
	};

	struct RayTracingInstanceGeometryDesc {
		GpuBufferRange instanceBuffer{};
		uint64_t stride{ 0 };
		uint32_t count{ 0 };
	};

	struct RayTracingGeometryDesc {
		RayTracingGeometryType type{ RayTracingGeometryType::Triangles };
		RayTracingGeometryFlags flags{ RTGeometry_None };
		RayTracingTriangleGeometryDesc triangles{};
		RayTracingAabbGeometryDesc aabbs{};
		RayTracingInstanceGeometryDesc instances{};
	};

	struct AccelerationStructureBuildInputs {
		RayTracingAccelerationStructureType type{ RayTracingAccelerationStructureType::BottomLevel };
		RayTracingAccelerationStructureBuildFlags flags{ RTASBuild_None };
		Span<RayTracingGeometryDesc> geometries{};
	};

	struct AccelerationStructurePrebuildInfo {
		uint64_t resultDataMaxSizeInBytes{ 0 };
		uint64_t scratchDataSizeInBytes{ 0 };
		uint64_t updateScratchDataSizeInBytes{ 0 };
	};

	struct AccelerationStructureDesc {
		RayTracingAccelerationStructureType type{ RayTracingAccelerationStructureType::BottomLevel };
		ResourceHandle storage{};
		uint64_t storageOffset{ 0 };
		uint64_t sizeBytes{ 0 };
		RayTracingAccelerationStructureBuildFlags flags{ RTASBuild_None };
		const char* debugName{ nullptr };
	};

	struct AccelerationStructureBuildDesc {
		RayTracingAccelerationStructureBuildMode mode{ RayTracingAccelerationStructureBuildMode::Build };
		AccelerationStructureHandle destination{};
		AccelerationStructureHandle source{};
		AccelerationStructureBuildInputs inputs{};
		GpuBufferRange scratch{};
	};

	struct AccelerationStructureCopyDesc {
		RayTracingAccelerationStructureCopyMode mode{ RayTracingAccelerationStructureCopyMode::Clone };
		AccelerationStructureHandle destination{};
		AccelerationStructureHandle source{};
		GpuBufferRange destinationBuffer{};
		GpuBufferRange sourceBuffer{};
	};

	struct AccelerationStructurePropertiesDesc {
		Span<AccelerationStructureHandle> accelerationStructures{};
		RayTracingAccelerationStructureProperty property{ RayTracingAccelerationStructureProperty::CompactedSize };
		GpuBufferRange destinationBuffer{};
	};

	// Opacity micromaps (DXR 1.2 / VK_EXT_opacity_micromap). Needs RayTracingFeatureInfo::opacityMicromap.
	//
	// An OMM array is built from:
	// - inputBuffer: the packed opacity states. Each OMM's data starts at its ByteOffset. Micro-triangle i of an OMM
	//   occupies bits [i*b, i*b + b) (b = 1 for OC1_2State, 2 for OC1_4State), little-endian within the data, with
	//   micro-triangles in the space-filling-curve order (BarycentricsToSpaceFillingCurveIndex in the Vulkan spec).
	//   A level-L OMM has 4^L micro-triangles. 4-state values: 0 transparent, 1 opaque, 2 unknown-transparent, 3 unknown-opaque.
	// - perOmmDescs: one 8-byte entry per OMM, the D3D12_RAYTRACING_OPACITY_MICROMAP_DESC layout:
	//   uint32 byteOffset (into inputBuffer), uint16 subdivisionLevel (0..12), uint16 format (RayTracingOpacityMicromapFormat).
	//   Use PackedRayTracingOpacityMicromapDesc. The stride may exceed 8 (4-byte aligned).
	// - histogram: how many OMMs of each (subdivisionLevel, format) pair perOmmDescs holds. Must match the descs exactly.
	// destination must be 128-byte aligned (the array address the CLAS/BLAS geometry references), scratch 256-byte aligned.
	// OMM array storage lives in a buffer in the acceleration-structure state, like any other RTAS.
	enum class RayTracingOpacityMicromapFormat : uint32_t { OC1_2State = 1, OC1_4State = 2 };

	// Special OMM index values, usable in place of an index in a geometry's OMM index buffer (signed, sign-extended for 8/16-bit indices).
	enum RayTracingOpacityMicromapSpecialIndex : int32_t {
		RTOmmSpecialIndex_FullyTransparent = -1,
		RTOmmSpecialIndex_FullyOpaque = -2,
		RTOmmSpecialIndex_FullyUnknownTransparent = -3,
		RTOmmSpecialIndex_FullyUnknownOpaque = -4,
		RTOmmSpecialIndex_ClusterSkipOpacityMicromap = -5, // Cluster (CLAS) geometry only: this triangle has no OMM.
	};

	enum RayTracingOpacityMicromapState : uint32_t {
		RTOmmState_Transparent = 0,
		RTOmmState_Opaque = 1,
		RTOmmState_UnknownTransparent = 2,
		RTOmmState_UnknownOpaque = 3,
	};

	struct RayTracingOpacityMicromapHistogramEntry {
		uint32_t count{ 0 };
		uint32_t subdivisionLevel{ 0 };
		RayTracingOpacityMicromapFormat format{ RayTracingOpacityMicromapFormat::OC1_4State };
	};

	struct RayTracingOpacityMicromapArrayInputs {
		RayTracingAccelerationStructureBuildFlags flags{ RTASBuild_None }; // PreferFastTrace / PreferFastBuild / AllowCompaction / MinimizeMemory
		Span<RayTracingOpacityMicromapHistogramEntry> histogram{};
	};

	struct RayTracingOpacityMicromapArrayBuildDesc {
		RayTracingOpacityMicromapArrayInputs inputs{};
		GpuBufferAddress inputBuffer{};
		GpuBufferStridedRange perOmmDescs{}; // buffer + offset + stride are used; size is informational.
		GpuBufferAddress destination{};
		GpuBufferAddress scratch{};
	};

	struct alignas(4) PackedRayTracingOpacityMicromapDesc {
		uint32_t byteOffset{ 0 };
		uint16_t subdivisionLevel{ 0 };
		uint16_t format{ static_cast<uint16_t>(RayTracingOpacityMicromapFormat::OC1_4State) };
	};
	static_assert(sizeof(PackedRayTracingOpacityMicromapDesc) == 8);

	enum class RayTracingClusterAccelerationStructureType : uint32_t { ClustersBottomLevel, TriangleCluster, TriangleClusterTemplate };
	// Compressed1 (D3D12 only): per-cluster 12-byte header (exponent, 24-bit xyz anchor, 1-16 bits per axis) followed by
	// bit-packed per-vertex offsets from the anchor. See the DXR 2.0 spec's "Compressed1 position encoding".
	enum class RayTracingClusterVertexFormat : uint32_t { Unknown, Float32x3, Float16x3, Float16x4, Snorm16x3, Snorm16x4, Compressed1 };
	enum class RayTracingClusterIndexFormat : uint32_t { None = 0, Uint8 = 1, Uint16 = 2, Uint32 = 4 };
	enum class RayTracingRtasOperationType : uint32_t { MoveObjects, BuildClustersBottomLevel, BuildTriangleCluster, BuildTriangleClusterTemplate, InstantiateTriangleCluster, GetClusterTemplateIndices, BuildPartitionedTopLevel };
	enum class RayTracingRtasOperationMode : uint32_t { ImplicitDestinations, ExplicitDestinations, ComputeSizes };
	enum class RayTracingPartitionedTlasOperationType : uint32_t { WriteInstance, UpdateInstance, WritePartitionTranslation };

	enum RayTracingClusterFlags : uint32_t {
		RTCluster_None = 0,
		RTCluster_AllowDisableOpacityMicromaps = 1u << 0,
	};

	enum RayTracingClusterGeometryFlags : uint32_t {
		RTClusterGeometry_None = 0,
		RTClusterGeometry_CullDisable = 1u << 0,
		RTClusterGeometry_NoDuplicateAnyHitInvocation = 1u << 1,
		RTClusterGeometry_Opaque = 1u << 2,
	};

	enum RayTracingRtasAddressResolutionFlags : uint32_t {
		RTASAddressResolution_None = 0,
		RTASAddressResolution_IndirectedDstImplicitData = 1u << 0,
		RTASAddressResolution_IndirectedScratchData = 1u << 1,
		RTASAddressResolution_IndirectedDstAddressArray = 1u << 2,
		RTASAddressResolution_IndirectedDstSizesArray = 1u << 3,
		RTASAddressResolution_IndirectedSrcInfosArray = 1u << 4,
		RTASAddressResolution_IndirectedSrcInfosCount = 1u << 5,
	};

	enum RayTracingPartitionedTlasInstanceFlags : uint32_t {
		RTPartitionedTlasInstance_None = 0,
		RTPartitionedTlasInstance_TriangleFacingCullDisable = 1u << 0,
		RTPartitionedTlasInstance_TriangleFlipFacing = 1u << 1,
		RTPartitionedTlasInstance_ForceOpaque = 1u << 2,
		RTPartitionedTlasInstance_ForceNonOpaque = 1u << 3,
		RTPartitionedTlasInstance_EnableExplicitBoundingBox = 1u << 4,
	};

	inline constexpr uint32_t RayTracingPartitionedTlasPartitionIndex_Global = ~0u;

	struct RayTracingClusterTriangleInputsDesc {
		RayTracingClusterVertexFormat vertexFormat{ RayTracingClusterVertexFormat::Float32x3 };
		// D3D12 takes this per batch. Vulkan takes it per argument (PackRayTracingClusterCountsAndFormats), so match the two.
		RayTracingClusterIndexFormat indexFormat{ RayTracingClusterIndexFormat::Uint8 };
		uint32_t maxGeometryIndexValue{ 0 };
		uint32_t maxClusterUniqueGeometryCount{ 1 };
		uint32_t maxClusterTriangleCount{ 0 };
		uint32_t maxClusterVertexCount{ 0 };
		uint32_t maxTotalTriangleCount{ 0 };
		uint32_t maxTotalVertexCount{ 0 };
		uint32_t minPositionTruncateBitCount{ 0 };
		uint32_t maxCompressedClusterPositionsSize{ 0 }; // Compressed1 only: largest header + vertex block of any cluster in the batch, in bytes.
		// Opacity micromaps. None: the batch's CLAS have no OMM index buffer (D3D12 then indexes sequentially from
		// OpacityMicromapBaseLocation if a per-argument OpacityMicromapArray is non-null). Otherwise the index size in
		// each argument's OpacityMicromapIndexBuffer; the stride must be a multiple of it and the buffer aligned to it.
		// The operation must also set RayTracingRtasOperationInputs::allowOpacityMicromaps.
		RayTracingClusterIndexFormat opacityMicromapIndexFormat{ RayTracingClusterIndexFormat::None };
		uint32_t maxOpacityMicromapIndicesPerCluster{ 0 }; // Distinct OMMs one cluster may reference. Used only with an index format.
	};

	using RayTracingClusterTemplateTriangleInputsDesc = RayTracingClusterTriangleInputsDesc;
	using RayTracingInstantiateClusterTemplateInputsDesc = RayTracingClusterTriangleInputsDesc;

	struct RayTracingClusterBottomLevelInputsDesc {
		uint32_t maxTotalClusterCount{ 0 };
		uint32_t maxClusterCountPerAccelerationStructure{ 0 };
	};

	struct RayTracingClusterMovesDesc {
		RayTracingClusterAccelerationStructureType type{ RayTracingClusterAccelerationStructureType::TriangleCluster };
		bool noMoveOverlap{ false };
		uint64_t maxMovedBytes{ 0 };
	};

	struct RayTracingPartitionedTlasInputsDesc {
		RayTracingAccelerationStructureBuildFlags flags{ RTASBuild_None };
		uint32_t instanceCount{ 0 };
		uint32_t maxInstancePerPartitionCount{ 0 };
		uint32_t partitionCount{ 0 };
		uint32_t maxInstanceInGlobalPartitionCount{ 0 };
		bool enablePartitionTranslation{ false };
	};

	struct RayTracingRtasOperationInputs {
		RayTracingRtasOperationType operationType{ RayTracingRtasOperationType::BuildTriangleCluster };
		RayTracingRtasOperationMode operationMode{ RayTracingRtasOperationMode::ImplicitDestinations };
		RayTracingAccelerationStructureBuildFlags flags{ RTASBuild_None };
		uint32_t maxAccelerationStructureCount{ 1 };
		const RayTracingClusterBottomLevelInputsDesc* clustersBottomLevel{ nullptr };
		const RayTracingClusterTriangleInputsDesc* triangleClusters{ nullptr };
		const RayTracingClusterMovesDesc* moveObjects{ nullptr };
		const RayTracingPartitionedTlasInputsDesc* partitionedTopLevel{ nullptr };
		// The operation interacts with CLAS, templates or cluster BLAS that reference OMMs. Must be set on every
		// operation type and mode that touches such objects: the CLAS build itself, the BLAS-from-CLAS build, moves,
		// get-sizes, and the matching prebuild-info queries. D3D12: RTAS_OPERATION_FLAG_ALLOW_OMM, or
		// CLUSTER_MOVE_OPERATION_FLAG_ALLOW_OMM for moves. Ignored for partitioned TLAS (no such flag).
		bool allowOpacityMicromaps{ false };
	};

	struct RayTracingRtasPrebuildInfo {
		uint64_t resultDataMaxSizeInBytes{ 0 };
		uint64_t scratchDataSizeInBytes{ 0 };
		uint64_t updateScratchDataSizeInBytes{ 0 };
	};

	struct RayTracingRtasBatchedOperationData {
		GpuBufferAddress dstImplicitData{};
		GpuBufferAddress scratchData{};
		GpuBufferStridedRange dstAddressesArray{};
		GpuBufferStridedRange dstSizesArray{};
		GpuBufferStridedRange srcInfosArray{};
		GpuBufferAddress srcInfosCount{};
		RayTracingRtasAddressResolutionFlags addressResolutionFlags{ RTASAddressResolution_None };
	};

	struct RayTracingPartitionedTlasOperationData {
		RayTracingPartitionedTlasInputsDesc input{};
		GpuBufferAddress srcAccelerationStructureData{};
		GpuBufferAddress dstAccelerationStructureData{};
		GpuBufferAddress scratchData{};
		GpuBufferAddress srcInfos{};
		GpuBufferAddress srcInfosCount{};
	};

	struct RayTracingRtasOperationDesc {
		RayTracingRtasOperationInputs inputs{};
		RayTracingRtasBatchedOperationData batched{};
		RayTracingPartitionedTlasOperationData partitionedTopLevel{};
	};

	struct alignas(8) PackedRayTracingClusterMoveObjectsInfo {
		uint64_t sourceAccelerationStructure{ 0 };
	};
	static_assert(sizeof(PackedRayTracingClusterMoveObjectsInfo) == 8);

	struct alignas(8) PackedRayTracingClusterBuildBottomLevelInfo {
		uint32_t clusterReferencesCount{ 0 };
		uint32_t clusterReferencesStride{ 0 };
		uint64_t clusterReferences{ 0 };
	};
	static_assert(sizeof(PackedRayTracingClusterBuildBottomLevelInfo) == 16);

	struct alignas(8) PackedRayTracingClusterBuildTriangleInfo {
		uint32_t clusterID{ 0 };
		uint32_t clusterFlags{ RTCluster_None };
		uint32_t countsAndFormats{ 0 };
		uint32_t baseGeometryIndexAndFlags{ 0 };
		uint16_t indexBufferStride{ 0 };
		uint16_t vertexBufferStride{ 0 };
		uint16_t geometryIndexAndFlagsBufferStride{ 0 };
		uint16_t opacityMicromapIndexBufferStride{ 0 };
		uint64_t indexBuffer{ 0 };
		uint64_t vertexBuffer{ 0 };
		uint64_t geometryIndexAndFlagsBuffer{ 0 };
		uint64_t opacityMicromapArray{ 0 };
		uint64_t opacityMicromapIndexBuffer{ 0 };
	};
	static_assert(sizeof(PackedRayTracingClusterBuildTriangleInfo) == 64);

	struct alignas(8) PackedRayTracingClusterBuildTriangleTemplateInfo {
		uint32_t clusterID{ 0 };
		uint32_t clusterFlags{ RTCluster_None };
		uint32_t countsAndFormats{ 0 };
		uint32_t baseGeometryIndexAndFlags{ 0 };
		uint16_t indexBufferStride{ 0 };
		uint16_t vertexBufferStride{ 0 };
		uint16_t geometryIndexAndFlagsBufferStride{ 0 };
		uint16_t opacityMicromapIndexBufferStride{ 0 };
		uint64_t indexBuffer{ 0 };
		uint64_t vertexBuffer{ 0 };
		uint64_t geometryIndexAndFlagsBuffer{ 0 };
		uint64_t opacityMicromapArray{ 0 };
		uint64_t opacityMicromapIndexBuffer{ 0 };
		uint64_t instantiationBoundingBoxLimit{ 0 };
	};
	static_assert(sizeof(PackedRayTracingClusterBuildTriangleTemplateInfo) == 72);

	struct alignas(8) PackedRayTracingClusterInstantiateTemplateInfo {
		uint32_t clusterIdOffset{ 0 };
		uint32_t geometryIndexOffset{ 0 };
		uint64_t clusterTemplateAddress{ 0 };
		uint64_t vertexBufferStartAddress{ 0 };
		uint64_t vertexBufferStrideInBytes{ 0 };
	};
	static_assert(sizeof(PackedRayTracingClusterInstantiateTemplateInfo) == 32);

	struct alignas(8) PackedRayTracingClusterGetTemplateIndicesInfo {
		uint64_t clusterTemplateAddress{ 0 };
	};
	static_assert(sizeof(PackedRayTracingClusterGetTemplateIndicesInfo) == 8);

	struct alignas(8) PackedRayTracingPartitionedTlasIndirectCommand {
		RayTracingPartitionedTlasOperationType operationType{ RayTracingPartitionedTlasOperationType::WriteInstance };
		uint32_t argumentCount{ 0 };
		uint64_t argumentDataStartAddress{ 0 };
		uint64_t argumentDataStrideInBytes{ 0 };
	};
	static_assert(sizeof(PackedRayTracingPartitionedTlasIndirectCommand) == 24);

	struct alignas(8) PackedRayTracingPartitionedTlasWriteInstanceData {
		float transform[3][4]{};
		float explicitAabb[6]{};
		uint32_t instanceID{ 0 };
		uint32_t instanceMask{ 0xFF };
		uint32_t instanceContributionToHitGroupIndex{ 0 };
		uint32_t instanceFlags{ RTPartitionedTlasInstance_None };
		uint32_t instanceIndex{ 0 };
		uint32_t partitionIndex{ 0 };
		uint64_t accelerationStructure{ 0 };
	};
	static_assert(sizeof(PackedRayTracingPartitionedTlasWriteInstanceData) == 104);

	struct alignas(8) PackedRayTracingPartitionedTlasUpdateInstanceData {
		uint32_t instanceIndex{ 0 };
		uint32_t instanceContributionToHitGroupIndex{ 0 };
		uint64_t accelerationStructure{ 0 };
	};
	static_assert(sizeof(PackedRayTracingPartitionedTlasUpdateInstanceData) == 16);

	struct PackedRayTracingPartitionedTlasWritePartitionTranslationData {
		uint32_t partitionIndex{ 0 };
		float partitionTranslation[3]{};
	};
	static_assert(sizeof(PackedRayTracingPartitionedTlasWritePartitionTranslationData) == 16);

	inline constexpr uint32_t PackRayTracingClusterGeometryIndexAndFlags(uint32_t geometryIndex, RayTracingClusterGeometryFlags geometryFlags) noexcept {
		return (geometryIndex & 0x00FFFFFFu) | ((static_cast<uint32_t>(geometryFlags) & 0x7u) << 29);
	}

	// GPU argument layouts for D3D12. The Packed* structs above follow the VK_NV extensions and only some of them
	// match DXR 2; the ones that differ have a D3D12 twin here, and rhi_dx12.cpp asserts each against d3d12.h.
	// Shaders write the matching layout through shaders/rhiRtasArgs.hlsli. These are shared between backends:
	// PackedRayTracingClusterMoveObjectsInfo, PackedRayTracingClusterBuildBottomLevelInfo,
	// PackedRayTracingPartitionedTlasIndirectCommand, PackedRayTracingPartitionedTlasUpdateInstanceData,
	// PackedRayTracingPartitionedTlasWritePartitionTranslationData.
	struct alignas(8) PackedDxr2ClusterBuildTriangleInfo {
		uint32_t clusterID{ 0 };
		uint32_t clusterFlags{ RTCluster_None };
		uint16_t triangleCount{ 0 };
		uint16_t uniqueVertexIndexCount{ 0 };
		uint32_t baseGeometryIndexAndFlags{ 0 };
		uint32_t opacityMicromapBaseLocation{ 0 };
		uint16_t vertexBufferStride{ 0 };
		uint16_t indexBufferStride{ 0 };
		uint16_t opacityMicromapIndexBufferStride{ 0 };
		uint16_t geometryIndexAndFlagsBufferStride{ 0 };
		uint16_t positionTruncateBitCount{ 0 };
		uint16_t reservedPadding{ 0 };
		uint64_t vertexBuffer{ 0 };
		uint64_t indexBuffer{ 0 };
		uint64_t geometryIndexAndFlagsBuffer{ 0 };
		uint64_t geometryIndexAndFlagsIndexBuffer{ 0 };
		uint64_t opacityMicromapArray{ 0 };
		uint64_t opacityMicromapIndexBuffer{ 0 };
	};
	static_assert(sizeof(PackedDxr2ClusterBuildTriangleInfo) == 80);

	struct alignas(8) PackedDxr2ClusterBuildTriangleTemplateInfo {
		PackedDxr2ClusterBuildTriangleInfo triangles{};
		uint64_t instantiationBoundingBoxLimit{ 0 };
		uint32_t compressed1Header{ 0 };
		uint32_t reservedPadding{ 0 };
	};
	static_assert(sizeof(PackedDxr2ClusterBuildTriangleTemplateInfo) == 96);

	struct alignas(8) PackedDxr2ClusterInstantiateTemplateInfo {
		int32_t geometryIndexOffset{ 0 };
		uint32_t clusterIdOffset{ 0 };
		uint64_t clusterTemplateAddress{ 0 };
		uint64_t vertexBufferStartAddress{ 0 };
		uint64_t vertexBufferStrideInBytes{ 0 };
	};
	static_assert(sizeof(PackedDxr2ClusterInstantiateTemplateInfo) == 32);

	struct alignas(8) PackedDxr2PartitionedTlasWriteInstanceData {
		float transform[3][4]{};
		uint32_t instanceID{ 0 };
		uint32_t instanceMask{ 0xFF };
		uint32_t instanceContributionToHitGroupIndex{ 0 };
		uint32_t instanceFlags{ 0 }; // PackDxr2PartitionedTlasInstanceFlags
		uint64_t accelerationStructure{ 0 };
		uint32_t instanceIndex{ 0 };
		uint32_t partitionIndex{ 0 };
		float explicitAabb[6]{};
	};
	static_assert(sizeof(PackedDxr2PartitionedTlasWriteInstanceData) == 104);

	inline constexpr uint32_t PackDxr2PartitionedTlasInstanceFlags(uint32_t flags) noexcept {
		// The low four bits agree. D3D12 keeps bits 4 and 5 for opacity micromaps, which moves the AABB flag up.
		return (flags & 0xFu) | ((flags & RTPartitionedTlasInstance_EnableExplicitBoundingBox) != 0 ? 0x40u : 0u);
	}

	inline constexpr uint32_t PackDxr2ClusterGeometryIndexAndFlags(uint32_t geometryIndex, RayTracingClusterGeometryFlags geometryFlags) noexcept {
		// No per-cluster cull-disable in D3D12: bit 29 is reserved, and culling is set by instance flags instead.
		return PackRayTracingClusterGeometryIndexAndFlags(geometryIndex, static_cast<RayTracingClusterGeometryFlags>(geometryFlags & ~RTClusterGeometry_CullDisable));
	}

	inline constexpr uint32_t PackRayTracingClusterCountsAndFormats(uint32_t triangleCount, uint32_t vertexCount, uint32_t positionTruncateBitCount, RayTracingClusterIndexFormat indexFormat, RayTracingClusterIndexFormat opacityMicromapIndexFormat = RayTracingClusterIndexFormat::None) noexcept {
		return (triangleCount & 0x1FFu) |
			((vertexCount & 0x1FFu) << 9) |
			((positionTruncateBitCount & 0x3Fu) << 18) |
			((static_cast<uint32_t>(indexFormat) & 0xFu) << 24) |
			((static_cast<uint32_t>(opacityMicromapIndexFormat) & 0xFu) << 28);
	}

	inline constexpr uint32_t PackRayTracingClusterInstantiationGeometryIndexOffset(uint32_t geometryIndexOffset) noexcept {
		return geometryIndexOffset & 0x00FFFFFFu;
	}

	struct RayTracingInstanceDesc {
		float transform[3][4]{};
		uint32_t instanceID{ 0 };
		uint32_t instanceMask{ 0xFF };
		uint32_t instanceContributionToHitGroupIndex{ 0 };
		RayTracingInstanceFlags flags{ RTInstance_None };
		AccelerationStructureHandle accelerationStructure{};
	};

	struct PackedRayTracingInstanceDesc {
		float transform[3][4]{};
		uint32_t instanceIDAndMask{ 0 };
		uint32_t contributionAndFlags{ 0 };
		uint64_t accelerationStructureDeviceAddress{ 0 };
	};
	static_assert(sizeof(PackedRayTracingInstanceDesc) == 64);

	inline PackedRayTracingInstanceDesc PackRayTracingInstanceDesc(const RayTracingInstanceDesc& desc, uint64_t accelerationStructureDeviceAddress) noexcept {
		PackedRayTracingInstanceDesc out{};
		for (uint32_t row = 0; row < 3; ++row) {
			for (uint32_t column = 0; column < 4; ++column) {
				out.transform[row][column] = desc.transform[row][column];
			}
		}
		out.instanceIDAndMask = (desc.instanceID & 0x00FFFFFFu) | ((desc.instanceMask & 0xFFu) << 24);
		out.contributionAndFlags = (desc.instanceContributionToHitGroupIndex & 0x00FFFFFFu) | ((static_cast<uint32_t>(desc.flags) & 0xFFu) << 24);
		out.accelerationStructureDeviceAddress = accelerationStructureDeviceAddress;
		return out;
	}

	inline uint64_t AlignRayTracingShaderRecordSize(uint64_t byteSize, uint64_t strideAlignment) noexcept {
		if (strideAlignment == 0) return byteSize;
		const uint64_t mask = strideAlignment - 1;
		return (byteSize + mask) & ~mask;
	}

	inline bool WriteRayTracingShaderRecord(void* dst, uint64_t dstBytes, const void* shaderIdentifier, uint32_t shaderIdentifierBytes, const void* localData = nullptr, uint32_t localDataBytes = 0) noexcept {
		if (!dst || !shaderIdentifier || dstBytes < static_cast<uint64_t>(shaderIdentifierBytes) + localDataBytes) return false;
		std::memcpy(dst, shaderIdentifier, shaderIdentifierBytes);
		if (localDataBytes != 0) {
			if (!localData) return false;
			std::memcpy(static_cast<uint8_t*>(dst) + shaderIdentifierBytes, localData, localDataBytes);
		}
		return true;
	}

	struct RayTracingShaderTableRegion {
		ResourceHandle buffer{};
		uint64_t offset{ 0 };
		uint64_t size{ 0 };
		uint64_t stride{ 0 };
	};

	struct RayTracingDispatchDesc {
		RayTracingShaderTableRegion rayGenerationShaderTable{};
		RayTracingShaderTableRegion missShaderTable{};
		RayTracingShaderTableRegion hitGroupTable{};
		RayTracingShaderTableRegion callableShaderTable{};
		uint32_t width{ 0 };
		uint32_t height{ 1 };
		uint32_t depth{ 1 };
	};

	struct RayTracingDispatchIndirectDesc {
		RayTracingShaderTableRegion rayGenerationShaderTable{};
		RayTracingShaderTableRegion missShaderTable{};
		RayTracingShaderTableRegion hitGroupTable{};
		RayTracingShaderTableRegion callableShaderTable{};
		GpuBufferAddress dimensionsBuffer{};
		GpuBufferAddress dispatchRaysDescBuffer{};
	};

	// What dispatchRaysDescBuffer holds, in device addresses. This is the layout of D3D12_DISPATCH_RAYS_DESC, so a CPU or a
	// shader can write one into a buffer without naming the backend.
	struct RayTracingDispatchRaysArguments {
		uint64_t rayGenerationAddress{ 0 };
		uint64_t rayGenerationSize{ 0 };
		uint64_t missAddress{ 0 };
		uint64_t missSize{ 0 };
		uint64_t missStride{ 0 };
		uint64_t hitGroupAddress{ 0 };
		uint64_t hitGroupSize{ 0 };
		uint64_t hitGroupStride{ 0 };
		uint64_t callableAddress{ 0 };
		uint64_t callableSize{ 0 };
		uint64_t callableStride{ 0 };
		uint32_t width{ 0 };
		uint32_t height{ 1 };
		uint32_t depth{ 1 };
		uint32_t padding{ 0 };
	};
	static_assert(sizeof(RayTracingDispatchRaysArguments) == 104);

	struct UavDesc {
		UavDim	dimension{ UavDim::Buffer };
		Format	formatOverride{ Format::Unknown }; // textures + typed buffers
		// Texture path
		union {
			struct { // ===== Buffer UAV =====
				BufferViewKind kind{ BufferViewKind::Raw }; // Raw/Structured/Typed
				// RAW: firstElement in 32-bit units; TYPED/STRUCTURED: in elements
				uint64_t firstElement{ 0 };
				uint32_t numElements{ 0 };
				uint32_t structureByteStride{ 0 }; // Structured only
				uint64_t counterOffsetInBytes{ 0 }; // optional, for append/consume buffers
			} buffer;
			struct { // ===== TEX1D =====
				uint32_t mipSlice{ 0 };
			} texture1D;
			struct { // ===== TEX1D ARRAY =====
				uint32_t mipSlice{ 0 };
				uint32_t firstArraySlice{ 0 };
				uint32_t arraySize{ 0 };
			} texture1DArray;
			struct { // ===== TEX2D =====
				uint32_t mipSlice{ 0 };
				uint32_t planeSlice{ 0 }; // for planar formats
			} texture2D;
			struct { // ===== TEX2D ARRAY =====
				uint32_t mipSlice{ 0 };
				uint32_t firstArraySlice{ 0 };
				uint32_t arraySize{ 0 };
				uint32_t planeSlice{ 0 }; // for planar formats
			} texture2DArray;
			struct { // ===== TEX2DMS =====
				// no fields
			} texture2DMS;
			struct { // ===== TEX2DMS ARRAY =====
				uint32_t firstArraySlice{ 0 };
				uint32_t arraySize{ 0 };
			} texture2DMSArray;
			struct { // ===== TEX3D =====
				uint32_t mipSlice{ 0 };
				uint32_t firstWSlice{ 0 };
				uint32_t wSize{ 0 };
			} texture3D;
		};
	};

	struct CbvDesc { uint64_t byteOffset = 0; uint32_t byteSize = 0; /* 256B aligned */ };

	// RTV/DSV descriptions (texture-only)
	struct RtvDesc {
		RtvDim dimension{ RtvDim::Texture2D };
		TextureSubresourceRange range{};
		Format formatOverride{ Format::Unknown };
	};
	struct DsvDesc {
		DsvDim dimension{ DsvDim::Texture2D };
		TextureSubresourceRange range{};
		Format formatOverride{ Format::Unknown };
		bool readOnlyDepth{ false };
		bool readOnlyStencil{ false };
	};

	// Command list binding for shader-visible heaps
	struct BoundDescriptorHeaps {
		DescriptorHeapHandle cbvSrvUav{};
		DescriptorHeapHandle sampler{};
	};

	enum class FillMode : uint32_t { Solid, Wireframe };
	enum class CullMode : uint32_t { None, Front, Back };
	// Appended values: those before InvDstAlpha are ABI.
	// BlendFactor/InvBlendFactor read the list's constant (CommandList::SetBlendFactor). SrcAlphaSat is a source factor
	// only. Src1* read the pixel shader's second output (dual-source blending, render target 0 only; Vulkan needs
	// FixedFunctionFeatureInfo::dualSourceBlend).
	enum class BlendFactor : uint32_t {
		One, Zero, SrcColor, InvSrcColor, SrcAlpha, InvSrcAlpha, DstColor, InvDstColor, DstAlpha, InvDstAlpha,
		BlendFactor, InvBlendFactor, SrcAlphaSat, Src1Color, InvSrc1Color, Src1Alpha, InvSrc1Alpha
	};
	enum class BlendOp : uint32_t { Add, Sub, RevSub, Min, Max };
	/** @brief A logic op on the render target's integer bits (D3D12_LOGIC_OP order; s = shader output, d = target). */
	enum class LogicOp : uint8_t {
		Clear, Set, Copy, CopyInverted, Noop, Invert, And, Nand, Or, Nor, Xor, Equiv,
		AndReverse,   // s & ~d
		AndInverted,  // ~s & d
		OrReverse,    // s | ~d
		OrInverted    // ~s | d
	};
	enum ColorWriteEnable : uint8_t { R = 1, G = 2, B = 4, A = 8, All = 0x0F };

	struct ShaderBinary { const void* data{}; uint32_t size{}; };

	// ---------------- Work Graphs (DX12 Work Graphs spec) ----------------
	// Note: Work graphs are currently a DX12-only feature in this RHI.

	// Mirrors D3D12_EXPORT_DESC usage for DXIL library subobjects.
	struct ShaderExportDesc {
		const char* name{};                 // Exported symbol name
		const char* exportToRename{ nullptr }; // Optional rename target (D3D12_EXPORT_DESC::ExportToRename)
	};

	// Mirrors D3D12_DXIL_LIBRARY_DESC.
	struct ShaderLibraryDesc {
		ShaderBinary dxil{};               // DXIL container
		Span<ShaderExportDesc> exports{};  // Optional explicit export list
	};

	// Mirrors D3D12_SUBOBJECT_TO_EXPORTS_ASSOCIATION for a local root signature.
	struct LocalRootAssociation {
		PipelineLayoutHandle localRootSignature{}; // Must be created with the "local" root signature flag on DX12
		Span<const char*> exports{};               // Export names to associate with this local root signature
	};

	// Mirrors D3D12_NODE_ID.
	struct NodeIDDesc {
		const char* name{};
		uint32_t arrayIndex{ 0 };
	};

	// Mirrors D3D12_NODE_OUTPUT_OVERRIDES.
	struct NodeOutputOverrideDesc {
		uint32_t outputIndex{ 0 };
		std::optional<NodeIDDesc> newName{};
		std::optional<bool> allowSparseNodes{};
		std::optional<uint32_t> maxRecords{};
		std::optional<uint32_t> maxRecordsSharedWithOutputIndex{};
	};

	// Common to compute launch modes: thread/coalescing/broadcasting.
	struct CommonComputeNodeOverridesDesc {
		std::optional<int32_t> localRootArgumentsTableIndex{}; // -1 = auto-assign
		std::optional<bool> isProgramEntry{};
		std::optional<NodeIDDesc> newName{};
		std::optional<NodeIDDesc> shareInputOf{};
		Span<NodeOutputOverrideDesc> outputOverrides{};
	};

	struct DispatchGrid3 { uint32_t x{}, y{}, z{}; };

	// Mirrors D3D12_BROADCASTING_LAUNCH_OVERRIDES.
	struct BroadcastingLaunchOverridesDesc : CommonComputeNodeOverridesDesc {
		std::optional<DispatchGrid3> dispatchGrid{};
		std::optional<DispatchGrid3> maxDispatchGrid{};
	};

	// Mirrors D3D12_COALESCING_LAUNCH_OVERRIDES.
	struct CoalescingLaunchOverridesDesc : CommonComputeNodeOverridesDesc {};

	// Mirrors D3D12_THREAD_LAUNCH_OVERRIDES.
	struct ThreadLaunchOverridesDesc : CommonComputeNodeOverridesDesc {};

	// Mirrors D3D12_COMMON_COMPUTE_NODE_OVERRIDES.
	struct CommonComputeOverridesOnlyDesc : CommonComputeNodeOverridesDesc {};

	// Mirrors D3D12_NODE_OVERRIDES_TYPE.
	enum class NodeOverridesType : uint32_t {
		None = 0,
		BroadcastingLaunch = 1,
		CoalescingLaunch = 2,
		ThreadLaunch = 3,
		CommonCompute = 4,
	};

	// Explicit node definition/override (mirrors D3D12_SHADER_NODE inside D3D12_NODE).
	struct NodeOverrideDesc {
		const char* shaderExport{};             // D3D12_SHADER_NODE::Shader
		NodeOverridesType overridesType{ NodeOverridesType::None };
		BroadcastingLaunchOverridesDesc broadcasting{};
		CoalescingLaunchOverridesDesc  coalescing{};
		ThreadLaunchOverridesDesc      thread{};
		CommonComputeOverridesOnlyDesc common{};
	};

	// Mirrors D3D12_WORK_GRAPH_FLAGS.
	enum WorkGraphFlags : uint32_t {
		WorkGraphFlagsNone = 0,
		WorkGraphFlagsIncludeAllAvailableNodes = 0x1,
		WorkGraphFlagsEntrypointGraphicsNodesRasterizeInOrder = 0x2,
	};

	// Mirrors D3D12_WORK_GRAPH_DESC.
	struct WorkGraphDesc {
		const char* programName{};              // D3D12_WORK_GRAPH_DESC::ProgramName
		WorkGraphFlags flags{ WorkGraphFlags::WorkGraphFlagsNone };
		PipelineLayoutHandle globalRootSignature{}; // GLOBAL_ROOT_SIGNATURE subobject
		Span<ShaderLibraryDesc> libraries{};
		Span<LocalRootAssociation> localRootAssociations{};
		Span<NodeOverrideDesc> explicitNodes{}; // D3D12_WORK_GRAPH_DESC::pExplicitlyDefinedNodes
		Span<NodeIDDesc> entrypoints{};         // D3D12_WORK_GRAPH_DESC::pEntrypoints
		bool allowStateObjectAdditions{ false }; // Adds D3D12_STATE_OBJECT_CONFIG_ALLOW_STATE_OBJECT_ADDITIONS
		const char* debugName{ nullptr };
	};

	struct WorkGraphNodeCpuInput {
		uint32_t entryPointIndex{};
		uint32_t numRecords{};
		const void* pRecords{};
		uint64_t recordByteStride{};
	};

	struct WorkGraphMultiNodeCpuInput {
		uint32_t numNodeInputs{};
		const WorkGraphNodeCpuInput* nodeInputs{};
		uint64_t nodeInputByteStride{};
	};

	// These are the GPU-side structs for GPU input: TODO: When VK introduces shader_enqueue, we'll need to take another look at this
	/*
	typedef struct D3D12_NODE_GPU_INPUT
	{
		UINT EntrypointIndex;
		UINT NumRecords;
		D3D12_GPU_VIRTUAL_ADDRESS_AND_STRIDE Records;
	} D3D12_NODE_GPU_INPUT;

	typedef struct D3D12_MULTI_NODE_GPU_INPUT
	{
		UINT NumNodeInputs;
		D3D12_GPU_VIRTUAL_ADDRESS_AND_STRIDE NodeInputs; // D3D12_GPU_NODE_INPUT array
	} D3D12_MULTI_NODE_GPU_INPUT;
	*/

	struct WorkGraphNodeGpuInput {
		ResourceHandle inputBuffer{};
		uint64_t inputAddressOffset{};
	};

	struct WorkGraphMultiNodeGpuInput {
		ResourceHandle inputBuffer{};
		uint64_t inputAddressOffset{};
	};

	enum class WorkGraphDispatchMode : uint32_t {
		NodeCpuInput,
		NodeGpuInput,
		MultiNodeCpuInput,
		MultiNodeGpuInput
	};

	struct WorkGraphDispatchDesc {
		WorkGraphDispatchMode dispatchMode{};
		union {
			WorkGraphNodeCpuInput nodeCpuInput;
			WorkGraphNodeGpuInput nodeGpuInput;
			WorkGraphMultiNodeCpuInput multiNodeCpuInput;
			WorkGraphMultiNodeGpuInput multiNodeGpuInput;
		};
	};

	struct RasterState {
		FillMode fill = FillMode::Solid;
		CullMode cull = CullMode::Back;
		// Which winding is the front face, with D3D's meaning on every backend: the winding of the triangle
		// as it lands on the render target, clip space being y-up. false (the default) makes the clockwise
		// face the front one, as D3D's default does; true the counter-clockwise one (FrontCounterClockwise).
		// The Vulkan backend's y-flipped viewport puts the image the same way up as D3D's, so it maps this to
		// the VkFrontFace of the same name, as DXVK does; callers never branch on the backend.
		bool frontCCW = false;
		float depthBias = 0;
		float   depthBiasClamp = 0;
		float   slopeScaledDepthBias = 0;
		bool    conservative = false;
		// Clip against the near and far planes (D3D12 DepthClipEnable). false skips that clip and clamps depth to the
		// viewport's range instead (Vulkan depthClampEnable); it needs FixedFunctionFeatureInfo::depthClipDisable.
		bool    depthClip = true;
		// How many viewports and scissors the pipeline reads (SV_ViewportArrayIndex picks one). Vulkan fixes the count in
		// the pipeline; D3D12 ignores it. Above 1 needs FixedFunctionFeatureInfo::maxViewports.
		uint32_t viewportCount = 1;
	};

	/** @brief What a stencil test does to the stored value (D3D12_STENCIL_OP / VkStencilOp). */
	enum class StencilOp : uint8_t { Keep, Zero, Replace, IncrSat, DecrSat, Invert, Incr, Decr };

	/** @brief The stencil test and its updates for one face (D3D12_DEPTH_STENCILOP_DESC / VkStencilOpState). */
	struct StencilFaceState {
		StencilOp failOp = StencilOp::Keep;       // the stencil test fails
		StencilOp depthFailOp = StencilOp::Keep;  // the stencil test passes and the depth test fails
		StencilOp passOp = StencilOp::Keep;       // both tests pass
		CompareOp func = CompareOp::Always;
	};

	struct DepthStencilState {
		bool depthEnable = true;
		bool depthWrite = true;
		CompareOp depthFunc = CompareOp::LessEqual;
		// Stencil. Off by default, as D3D12's default desc has it. The reference value is command list state
		// (CommandList::SetStencilRef). "Front" means what RasterState::frontCCW makes the front face, on every backend.
		bool stencilEnable = false;
		uint8_t stencilReadMask = 0xFF;
		uint8_t stencilWriteMask = 0xFF;
		StencilFaceState front{};
		StencilFaceState back{};
	};

	struct BlendAttachment {
		bool enable = false;
		BlendFactor srcColor = BlendFactor::One;
		BlendFactor dstColor = BlendFactor::Zero;
		BlendOp     colorOp = BlendOp::Add;
		BlendFactor srcAlpha = BlendFactor::One;
		BlendFactor dstAlpha = BlendFactor::Zero;
		BlendOp     alphaOp = BlendOp::Add;
		ColorWriteEnable     writeMask = ColorWriteEnable::All; // RGBA
	};
	struct BlendState {
		bool alphaToCoverage = false;
		bool independentBlend = false;
		uint32_t numAttachments = 1;
		BlendAttachment attachments[8]{};
		// A logic op instead of blending, on every attachment (their enable is ignored while it is on). It applies to
		// integer formats. Needs FixedFunctionFeatureInfo::logicOp.
		bool logicOpEnable = false;
		LogicOp logicOp = LogicOp::Noop;
		// Which samples the draw may write (D3D12 SampleMask, Vulkan pSampleMask). All bits: every sample.
		uint32_t sampleMask = 0xFFFFFFFFu;
	};

	struct RenderTargets {
		uint32_t count = 0;
		Format   formats[8]{ Format::Unknown };
	};
	struct SampleDesc { uint32_t count = 1; uint32_t quality = 0; };

	enum class InputRate : uint8_t { PerVertex, PerInstance };

	// Sentinel like D3D12_APPEND_ALIGNED_ELEMENT: auto-place next at natural alignment.
	inline constexpr uint32_t APPEND_ALIGNED = 0xFFFFFFFFu;

	// One vertex buffer binding (D3D12 InputSlot / Vulkan binding).
	struct InputBindingDesc {
		uint32_t  binding = 0;                // 0..N-1
		uint32_t  stride = 0;                 // bytes; 0 means "compute from attributes"
		InputRate rate = InputRate::PerVertex;
		uint32_t  instanceStepRate = 1;       // DX12: InstanceDataStepRate; Vulkan: divisor (needs EXT)
	};

	// One vertex attribute (D3D12 element / Vulkan attribute).
	struct InputAttributeDesc {
		uint32_t  binding = 0;              // which binding this attribute reads from
		uint32_t  offset = APPEND_ALIGNED;  // byte offset within binding
		Format    format = Format::Unknown; // data format
		// Either provide HLSL semantics (for DX12) or GLSL/SPIR-V location (for Vulkan) or both.
		const char* semanticName = nullptr; // e.g., "POSITION","NORMAL","TEXCOORD"
		uint32_t    semanticIndex = 0;      // e.g., TEXCOORD1 -> 1
		uint32_t    location = 0xFFFFFFFFu; // Vulkan location; 0xFFFFFFFFu => auto-assign
	};

	struct InputLayoutDesc {
		const InputBindingDesc* bindings = nullptr;
		uint32_t                  numBindings = 0;
		const InputAttributeDesc* attributes = nullptr;
		uint32_t                  numAttributes = 0;
	};

	// A finalized layout with concrete offsets/strides/locations resolved.
	struct FinalizedInputLayout {
		std::vector<InputBindingDesc>   bindings;
		std::vector<InputAttributeDesc> attributes;
	};

	// Align v up to a multiple of a.
	static inline uint32_t AlignUp(uint32_t v, uint32_t a) { return (v + (a - 1)) & ~(a - 1); }

	// Produce concrete offsets (replacing APPEND_ALIGNED), default strides, and auto locations.
	inline FinalizedInputLayout Finalize(const InputLayoutDesc& in)
	{
		FinalizedInputLayout out;
		out.bindings.assign(in.bindings, in.bindings + in.numBindings);
		out.attributes.assign(in.attributes, in.attributes + in.numAttributes);

		// Per-binding running cursor for APPEND_ALIGNED offsets.
		std::unordered_map<uint32_t, uint32_t> cursor;

		// Ensure cursors exist.
		for (const auto& b : out.bindings) cursor[b.binding] = 0;

		// Resolve offsets.
		for (auto& a : out.attributes) {
			const uint32_t elemSize = FormatByteSize(a.format);
			// Natural alignment: commonly min(elemSize, 4) is sufficient; tweak if we need 8/16 for 64/128-bit.
			const uint32_t align = (elemSize >= 4) ? 4 : elemSize;
			if (a.offset == APPEND_ALIGNED) {
				uint32_t& cur = cursor[a.binding];
				cur = AlignUp(cur, align);
				a.offset = cur;
				cur += elemSize;
			}
			else {
				// Keep cursor at least past this attribute for stride computation
				uint32_t& cur = cursor[a.binding];
				cur = (std::max)(cur, AlignUp(a.offset + elemSize, align));
			}
		}

		// Default strides if zero: use cursor (max end) per binding.
		for (auto& b : out.bindings) {
			if (b.stride == 0) b.stride = cursor[b.binding];
		}

		// Auto-assign locations if not provided: assign in declaration order within each binding
		// or globally; here we do global increasing order.
		uint32_t nextLoc = 0;
		for (auto& a : out.attributes) {
			if (a.location == 0xFFFFFFFFu) a.location = nextLoc++;
		}

		return out;
	}

	enum class PrimitiveTopology : uint32_t { Unknown, PointList, LineList, LineStrip, TriangleList, TriangleStrip, TriangleFan };
	// Whether both are points, both lines or both triangles. A pipeline draws one kind, so binding it over a list with another kind sets
	// the topology the pipeline was created with; SetPrimitiveTopology picks among the kind's others.
	constexpr bool SameTopologyKind(PrimitiveTopology a, PrimitiveTopology b) noexcept {
		const auto kind = [](PrimitiveTopology t) { return t >= PrimitiveTopology::TriangleList ? 3 : t >= PrimitiveTopology::LineList ? 2 : t == PrimitiveTopology::PointList ? 1 : 0; };
		return kind(a) == kind(b);
	}
	enum class RayTracingShaderGroupType : uint32_t { General, TrianglesHitGroup, ProceduralHitGroup };
	// RTPipeline_AllowOpacityMicromaps: without it, TraceRay ignores OMMs (geometry acts as plain non-opaque). Needs RayTracingFeatureInfo::opacityMicromap.
	enum RayTracingPipelineFlags : uint32_t { RTPipeline_None = 0, RTPipeline_SkipTriangles = 1u << 0, RTPipeline_SkipProceduralPrimitives = 1u << 1, RTPipeline_AllowClusteredGeometry = 1u << 2, RTPipeline_AllowOpacityMicromaps = 1u << 3 };

	enum class PsoSubobj : uint32_t {
		Layout,
		Shader,           // AS/MS/VS/PS -> stage inside payload
		Rasterizer,
		Blend,
		DepthStencil,
		RTVFormats,
		DSVFormat,
		Sample,
		Flags,             // optional backend-specific flags bitset
		InputLayout,    // optional, graphics only
		PrimitiveTopology, // required, graphics only
		RayTracingPipeline
	};

	struct RayTracingShaderGroupDesc {
		RayTracingShaderGroupType type{ RayTracingShaderGroupType::General };
		const char* name{};
		const char* generalShader{};
		const char* closestHitShader{};
		const char* anyHitShader{};
		const char* intersectionShader{};
	};

	struct RayTracingShaderConfigDesc { uint32_t maxPayloadSizeInBytes{ 0 }; uint32_t maxAttributeSizeInBytes{ 8 }; };
	struct RayTracingPipelineConfigDesc { uint32_t maxTraceRecursionDepth{ 1 }; };

	struct SubobjLayout { PipelineLayoutHandle layout{}; };
	struct SubobjShader {
		ShaderStage stage{};
		ShaderBinary bytecode{};
		std::string entryPoint{};
		// Lanes per wave the shader should run with; 0 leaves it to the driver. Vulkan honours it for a pixel or compute stage on a device
		// with several sizes (AMD: 32 and 64) that supports it. Others ignore it, so it must not change what the shader computes.
		uint32_t preferredWaveSize{};
	};
	struct SubobjRaster { RasterState rs{}; };
	struct SubobjBlend { BlendState bs{}; };
	struct SubobjDepth { DepthStencilState ds{}; };
	struct SubobjRTVs { RenderTargets rt{}; };
	struct SubobjDSV { Format dsv = Format::Unknown; };
	struct SubobjSample { SampleDesc sd{}; };
	struct SubobjInputLayout { FinalizedInputLayout il{}; }; // optional, for graphics
	struct SubobjPrimitiveTopology { PrimitiveTopology pt{}; }; // required for graphics
	struct SubobjRayTracingPipeline {
		PipelineLayoutHandle globalLayout{};
		Span<SubobjShader> shaders{};
		Span<RayTracingShaderGroupDesc> shaderGroups{};
		Span<LocalRootAssociation> localRootAssociations{};
		Span<PipelineHandle> libraries{};
		RayTracingShaderConfigDesc shaderConfig{};
		RayTracingPipelineConfigDesc pipelineConfig{};
		RayTracingPipelineFlags flags{ RTPipeline_None };
		bool library{ false };
	};
	enum PipelineFlags : uint32_t {
		PipelineFlags_None = 0,
		// The pipeline can be placed in an IndirectPipelineSet (Vulkan: VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_EXT).
		// Only set it where needed: drivers keep extra metadata for such pipelines.
		PipelineFlags_IndirectBindable = 1u << 0,
		// Graphics pipelines with vertex input also get dynamic vertex strides (the VertexBuffer indirect
		// argument sets them): bind their vertex buffers with VertexBufferView::stride set.
	};
	struct SubobjFlags { PipelineFlags flags{ PipelineFlags_None }; }; // optional

	struct PipelineStreamItem {
		PsoSubobj type;
		const void* data;   // points to one of the Subobj* structs above
		uint32_t   size;    // sizeof(that struct)
	};

	// Convenience makers
	inline PipelineStreamItem Make(const SubobjLayout& x) { return { PsoSubobj::Layout, &x,  sizeof(x) }; }
	inline PipelineStreamItem Make(const SubobjShader& x) { return { PsoSubobj::Shader, &x,  sizeof(x) }; }
	inline PipelineStreamItem Make(const SubobjRaster& x) { return { PsoSubobj::Rasterizer, &x, sizeof(x) }; }
	inline PipelineStreamItem Make(const SubobjBlend& x) { return { PsoSubobj::Blend, &x,   sizeof(x) }; }
	inline PipelineStreamItem Make(const SubobjDepth& x) { return { PsoSubobj::DepthStencil, &x, sizeof(x) }; }
	inline PipelineStreamItem Make(const SubobjRTVs& x) { return { PsoSubobj::RTVFormats, &x, sizeof(x) }; }
	inline PipelineStreamItem Make(const SubobjDSV& x) { return { PsoSubobj::DSVFormat, &x, sizeof(x) }; }
	inline PipelineStreamItem Make(const SubobjSample& x) { return { PsoSubobj::Sample, &x,  sizeof(x) }; }
	inline PipelineStreamItem Make(const SubobjInputLayout& x) { return { PsoSubobj::InputLayout, &x, sizeof(x) }; }
	inline PipelineStreamItem Make(const SubobjPrimitiveTopology& x) { return { PsoSubobj::PrimitiveTopology, &x, sizeof(x) }; }
	inline PipelineStreamItem Make(const SubobjRayTracingPipeline& x) { return { PsoSubobj::RayTracingPipeline, &x, sizeof(x) }; }
	inline PipelineStreamItem Make(const SubobjFlags& x) { return { PsoSubobj::Flags, &x, sizeof(x) }; }

	// ---------------- Pass & barriers (minimal) ----------------

	enum class LoadOp : uint32_t { Load, Clear, DontCare }; enum class StoreOp : uint32_t { Store, DontCare };
	enum class ClearValueType : uint32_t { Color, DepthStencil };
	struct DepthStencilClearValue { float depth = 1.0f; uint8_t stencil = 0; };
	struct ClearValue {
		ClearValueType type = ClearValueType::Color;
		Format format = Format::Unknown;
		// union
		union {
			float rgba[4]{ 0,0,0,1 };
			DepthStencilClearValue depthStencil;
		};
	};
	struct ColorAttachment {
		DescriptorSlot rtv{};
		LoadOp loadOp = LoadOp::Load;
		StoreOp storeOp = StoreOp::Store;
		ClearValue clear{};
		ResourceHandle resource{};  // Required for LoadOp::DontCare (DiscardResource)
		// For LoadOp::DontCare: the mip level of `rtv`, of which the view's array slices are discarded. -1 discards the whole texture, so
		// only a view of a single-subresource texture, or a first use of all of it, may leave it.
		int8_t mipSlice = -1;
	};

	struct DepthAttachment {
		DescriptorSlot dsv{};
		LoadOp  depthLoad = LoadOp::Load;
		StoreOp depthStore = StoreOp::Store;
		LoadOp  stencilLoad = LoadOp::DontCare;
		StoreOp stencilStore = StoreOp::DontCare;
		ClearValue clear{};
		bool readOnly = false;
		ResourceHandle resource{};  // Required for LoadOp::DontCare (DiscardResource)
	};

	// The most viewports and scissors a list sets at once (D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE).
	inline constexpr uint32_t MAX_VIEWPORTS = 16;

	/**
	 * @brief A viewport in D3D's convention on every backend: (x, y) is its top-left corner in pixels, y growing
	 * downwards. The Vulkan backend flips it as BeginPass does, so callers never branch on the backend. A viewport with
	 * no width or no height draws nothing, as on D3D (Vulkan sets it as 1x1 with an empty scissor).
	 */
	struct Viewport {
		float x = 0.0f, y = 0.0f, width = 0.0f, height = 0.0f;
		float minDepth = 0.0f, maxDepth = 1.0f;
	};

	/**
	 * @brief A scissor rectangle in pixels, top-left origin as Viewport. Parts left of or above 0 are cut off, and
	 * parts past INT32_MAX too, so D3D's "no scissor" rectangles of huge extents are valid on Vulkan.
	 */
	struct ScissorRect {
		int32_t x = 0, y = 0;
		uint32_t width = 0, height = 0;
	};

	/** @brief Where a pass's draws are recorded (PassBeginInfo::contents). */
	enum class PassContents : uint8_t { Inline, SecondaryLists };

	struct PassBeginInfo {
		Span<ColorAttachment> colors{};
		const DepthAttachment* depth{};
		uint32_t width = 0, height = 0;  // render area, viewport and scissor extent
		// Top-left of the render area, viewport and scissor, in pixels. Zero draws over the whole
		// attachment, which is what a pass that owns its target wants; a pass that writes one rectangle
		// of a shared target - a shadow map holding two paraboloid hemispheres in one array slice, say -
		// sets it, and the extent above covers that rectangle alone.
		uint32_t x = 0, y = 0;
		const char* debugName = nullptr;
		float minDepth = 0.0f, maxDepth = 1.0f;  // the viewport's depth range
		// SecondaryLists: the pass's draws come from secondary lists (CommandList::ExecuteCommands), and ExecuteCommands is the
		// only command valid on this list until EndPass. The viewport and scissor are not set here: each secondary sets its own
		// (SecondaryInheritance). Vulkan: VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT. Ignored on D3D12, whose bundles
		// mix freely with inline commands.
		PassContents contents = PassContents::Inline;
	};

	/**
	 * @brief What a secondary list (Device::CreateSecondaryCommandList) is recorded for: the pass it will be executed in.
	 *
	 * Nothing is inherited from the list that executes it: heaps, layout, pipeline, push data, index buffer and topology are
	 * bound inside the secondary. BeginSecondary sets the viewport (flipped, as BeginPass does) and scissor from the rectangle
	 * here, since dynamic state is not inherited either. The formats and sample count must match the executing pass's.
	 *
	 * D3D12 records a secondary as a bundle: it inherits the executing list's render targets, viewport and scissor (a bundle
	 * cannot set them, so the rectangle here is unused there), and its SetDescriptorHeaps must name the heaps the executing list
	 * has bound.
	 */
	struct SecondaryInheritance {
		Span<const Format> colorFormats{};
		Format depthFormat = Format::Unknown;    // Unknown: no depth attachment
		Format stencilFormat = Format::Unknown;  // Unknown: no stencil attachment
		uint32_t sampleCount = 1;
		// The render area, viewport and scissor the secondary sets itself.
		uint32_t x = 0, y = 0, width = 0, height = 0;
		float minDepth = 0.0f, maxDepth = 1.0f;
		// The recording may be pending in several executions at once (replayed by several frames in flight).
		// Vulkan: VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT. D3D12 bundles always may.
		bool simultaneousUse = false;
		// False: recorded for execution outside any pass, not inside one - copies, barriers and dispatches are valid in it, draws
		// are not, and every field above but simultaneousUse is unused. Vulkan only (no RENDER_PASS_CONTINUE, no rendering
		// inheritance, no viewport or scissor); D3D12 bundles can hold neither copies nor barriers, so BeginSecondary returns
		// Unsupported there.
		bool insideRendering = true;
		const char* debugName = nullptr;
	};
	enum ResourceFlags : uint32_t {
		RF_None = 0,
		RF_AllowRenderTarget = 1 << 0,
		RF_AllowDepthStencil = 1 << 1,
		RF_AllowUnorderedAccess = 1 << 2,
		RF_DenyShaderResource = 1 << 3,
		RF_AllowCrossAdapter = 1 << 4,
		RF_AllowSimultaneousAccess = 1 << 5,
		RF_VideoDecodeReferenceOnly = 1 << 6,
		RF_VideoEncodeReferenceOnly = 1 << 7,
		RF_RaytracingAccelerationStructure = 1 << 8,
		RF_UseTightAlignment = 1 << 9,
		RF_TextureCubeCompatible = 1 << 10,
		// A buffer that needs a D3D12 resource of its own. D3D12 packs small buffers as ranges of a shared resource, at 512-byte
		// starts. Such a buffer cannot take a structured view whose stride does not divide 512, or a UAV counter (4096-byte
		// placement). Vulkan ignores it.
		RF_OwnResource = 1 << 11
	};
	// Define |= for ResourceFlags
	inline ResourceFlags operator|(ResourceFlags a, ResourceFlags b) {
		return static_cast<ResourceFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
	}
	inline ResourceFlags& operator|=(ResourceFlags& a, ResourceFlags b) {
		a = a | b;
		return a;
	}
	struct BufferDesc {
		uint64_t     sizeBytes = 0;
	};
	struct TextureDesc {
		Format       format = Format::Unknown;
		uint32_t     width = 1;
		uint32_t     height = 1;
		uint16_t     depthOrLayers = 1;     // depth for 3D, arraySize otherwise
		uint16_t     mipLevels = 1;
		uint32_t     sampleCount = 1;
		ResourceLayout initialLayout = ResourceLayout::Undefined;
		const ClearValue* optimizedClear = nullptr;    // optional, if RTV/DSV
	};

	enum class HeapType {
		DeviceLocal, // D3D12: DEFAULT; Vulkan: DEVICE_LOCAL
		HostVisibleCoherent, // D3D12: UPLOAD; Vulkan: HOST_VISIBLE + HOST_COHERENT
		Upload = HostVisibleCoherent,
		HostVisibleCached, // D3D12: READBACK; Vulkan: HOST_VISIBLE + HOST_CACHED
		Readback = HostVisibleCached,
		HostCached, // D3D12: CUSTOM; Vulkan: HOST_CACHED
		HostVisibleDeviceLocal, // D3D12: GPU_UPLOAD; Vulkan: HOST_VISIBLE + DEVICE_LOCAL
		GPUUpload = HostVisibleDeviceLocal,
		Custom, // D3D12: CUSTOM; Vulkan: CUSTOM
		// GPU memory in system RAM, for any resource, with no CPU access. Where a device-local resource goes when VRAM is
		// short. D3D12: CUSTOM, pool L0, CPU page NOT_AVAILABLE. Vulkan: a memory type outside the device-local heaps, which
		// a UMA device does not have (creation fails there).
		SystemMemory
	};

	enum class HeapFlags : uint32_t {
		None = 0,
		AllowOnlyBuffers = 1u << 0,  // D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS
		AllowOnlyNonRtDsTextures = 1u << 1,  // D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES
		AllowOnlyRtDsTextures = 1u << 2,  // D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES
		DenyBuffers = 1u << 3,  // D3D12_HEAP_FLAG_DENY_BUFFERS
		DenyRtDsTextures = 1u << 4,  // D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES
		DenyNonRtDsTextures = 1u << 5,  // D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES
		Shared = 1u << 6,  // D3D12_HEAP_FLAG_SHARED
		SharedCrossAdapter = 1u << 7,  // D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER
		CreateNotResident = 1u << 8,  // D3D12_HEAP_FLAG_CREATE_NOT_RESIDENT
		CreateNotZeroed = 1u << 9,  // D3D12_HEAP_FLAG_CREATE_NOT_ZEROED
		AllowAllBuffersAndTextures = 1u << 10,  // D3D12_HEAP_FLAG_ALLOW_ALL_BUFFERS_AND_TEXTURES
		AllowDisplay = 1u << 11,  // D3D12_HEAP_FLAG_ALLOW_DISPLAY
		HardwareProtected = 1u << 12,  // D3D12_HEAP_FLAG_HARDWARE_PROTECTED 
		AllowWriteWatch = 1u << 13,  // D3D12_HEAP_FLAG_ALLOW_WRITE_WATCH
		AllowCrossAdapterShaderAtomics = 1u << 14,  // D3D12_HEAP_FLAG_ALLOW_SHADER_ATOMICS
	};

	inline constexpr HeapFlags operator|(const HeapFlags a, const HeapFlags b) {
		return static_cast<HeapFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
	}
	inline constexpr HeapFlags& operator|=(HeapFlags& a, const HeapFlags b) { a = a | b; return a; }

	inline constexpr uint32_t to_u32(HeapFlags v) {
		return static_cast<uint32_t>(v);
	}

	inline constexpr HeapFlags operator&(HeapFlags a, HeapFlags b) {
		return static_cast<HeapFlags>(to_u32(a) & to_u32(b));
	}
	inline constexpr HeapFlags& operator&=(HeapFlags& a, HeapFlags b) {
		a = a & b;
		return a;
	}

	inline constexpr HeapFlags operator~(HeapFlags a) {
		return static_cast<HeapFlags>(~to_u32(a));
	}
	inline constexpr HeapFlags operator^(HeapFlags a, HeapFlags b) {
		return static_cast<HeapFlags>(to_u32(a) ^ to_u32(b));
	}
	inline constexpr HeapFlags& operator^=(HeapFlags& a, HeapFlags b) {
		a = a ^ b;
		return a;
	}
	// == operator
	inline constexpr bool operator==(HeapFlags a, HeapFlags b) {
		return to_u32(a) == to_u32(b);
	}

	inline constexpr bool operator==(HeapFlags a, uint32_t b) {
		return to_u32(a) == b;
	}

	inline constexpr bool operator!=(HeapFlags a, HeapFlags b) {
		return !(a == b);
	}

	inline constexpr bool operator!=(HeapFlags a, uint32_t b) {
		return !(a == b);
	}

	template <class E>
	constexpr bool Any(E e) noexcept
		requires std::is_enum_v<E>
	{
#if __cpp_lib_to_underlying >= 202102L
		return std::to_underlying(e) != 0;
#else
		return static_cast<std::underlying_type_t<E>>(e) != 0;
#endif
	}

	enum class ResourceType : uint32_t { Unknown, Buffer, Texture1D, Texture2D, Texture3D, AccelerationStructure };

	// How long a resource's contents live. BasicRHI only carries it; the layer above gives it meaning (OpenRenderGraph moves a
	// resource's memory by it: what a move must copy, and when the switch may happen). Every created resource states one:
	// creation refuses Unspecified.
	enum class ContentLifetime : uint8_t {
		Unspecified,  // refused at creation
		Transient,    // written before any read each frame, read only within that frame
		History,      // read in a later frame (ping-pong, temporal accumulation)
		Persistent,   // written now and then (once, on a settings change, by streaming), read across frames
		Static,       // written once, then only read (sealed)
	};
	constexpr const char* ContentLifetimeName(ContentLifetime value) noexcept {
		switch (value) {
		case ContentLifetime::Transient: return "Transient";
		case ContentLifetime::History: return "History";
		case ContentLifetime::Persistent: return "Persistent";
		case ContentLifetime::Static: return "Static";
		default: return "Unspecified";
		}
	}

	struct ResourceDesc {
		ResourceType type = ResourceType::Unknown;
		HeapType heapType = HeapType::DeviceLocal;
		HeapFlags heapFlags = HeapFlags::None;
		ResourceFlags resourceFlags;
		const char* debugName = nullptr;
		Span<Format> castableFormats;
		QueueSharing queueSharing = QueueSharing::Exclusive;
		// Required: creation (committed, placed, through the allocator) refuses Unspecified.
		ContentLifetime contentLifetime = ContentLifetime::Unspecified;
		union {
			TextureDesc texture;
			BufferDesc buffer;
		};
	};

	struct HeapDesc {
		uint64_t   sizeBytes = 0; // total heap size
		uint64_t   alignment = 0; // 0 -> choose default; otherwise 64KB or 4MB (MSAA) on DX12
		HeapType     memory = HeapType::DeviceLocal; // maps to HEAP_PROPERTIES.Type
		HeapFlags  flags = HeapFlags::None;
		const char* debugName{ nullptr };
		// A SystemMemory heap on Vulkan: the memory types its resources can all live in (ResourceAllocationInfo::systemMemoryTypes).
		uint32_t systemMemoryTypes = 0;
	};

	struct VertexBufferView { ResourceHandle buffer{}; uint64_t offset = 0; uint32_t sizeBytes = 0; uint32_t stride = 0; };
	struct IndexBufferView { ResourceHandle buffer{}; uint32_t sizeBytes = 0; uint64_t offset = 0; Format format; };

	enum class Stage : uint32_t { Top, Draw, Pixel, Compute, Copy, Bottom };

	// ---------------- Submission & timelines (thin) ----------------
	struct TimelinePoint { TimelineHandle t; uint64_t value = 0; };
	struct SubmitDesc { Span<TimelinePoint> waits{}; Span<TimelinePoint> signals{}; };

	// --- Texture / Buffer / Global barrier descriptions ---
	struct TextureBarrier {
		enum class ExternalOwnership : uint8_t { None, Acquire, Release };
		ResourceHandle        texture{};
		TextureSubresourceRange range{}; // baseMip/mipCount, baseLayer/layerCount
		ResourceSyncState    beforeSync{ ResourceSyncState::None };
		ResourceSyncState    afterSync{ ResourceSyncState::None };
		ResourceAccessType   beforeAccess{ ResourceAccessType::None };
		ResourceAccessType   afterAccess{ ResourceAccessType::None };
		ResourceLayout       beforeLayout{ ResourceLayout::Undefined };
		ResourceLayout       afterLayout{ ResourceLayout::Undefined };
		bool discard{ false }; // if true, contents before the barrier are undefined (can skip some sync on certain APIs)
		ExternalOwnership externalOwnership{ ExternalOwnership::None };
		// Intra-device queue-family ownership (see QueueOwnership). ownershipPeer is
		// the other family: the new owner for Release, the previous owner for Acquire.
		QueueOwnership queueOwnership{ QueueOwnership::None };
		QueueKind ownershipPeer{ QueueKind::Graphics };
	};

	struct BufferBarrier {
		enum class ExternalOwnership : uint8_t { None, Acquire, Release };
		ResourceHandle       buffer{};
		uint64_t             offset{ 0 };
		uint64_t             size{ ~0ull }; // ~0 -> whole resource from offset
		ResourceSyncState    beforeSync{ ResourceSyncState::None };
		ResourceSyncState    afterSync{ ResourceSyncState::None };
		ResourceAccessType   beforeAccess{ ResourceAccessType::None };
		ResourceAccessType   afterAccess{ ResourceAccessType::None };
		bool discard{ false };
		ExternalOwnership externalOwnership{ ExternalOwnership::None };
		QueueOwnership queueOwnership{ QueueOwnership::None };
		QueueKind ownershipPeer{ QueueKind::Graphics };
	};

	struct GlobalBarrier {
		ResourceSyncState    beforeSync{ ResourceSyncState::None };
		ResourceSyncState    afterSync{ ResourceSyncState::None };
		ResourceAccessType   beforeAccess{ ResourceAccessType::None };
		ResourceAccessType   afterAccess{ ResourceAccessType::None };
	};

	// Orders every prior command/memory write against every later command/access on the
	// same queue. Barrier scopes extend across submissions, so a host that shares a queue
	// with another API (e.g. an adopted DXVK queue) can use this at its entry and exit
	// points instead of per-resource barriers or semaphores.
	inline GlobalBarrier FullMemoryBarrier() noexcept {
		const ResourceAccessType writes = static_cast<ResourceAccessType>(
			ResourceAccessType::RenderTarget | ResourceAccessType::UnorderedAccess | ResourceAccessType::DepthReadWrite
			| ResourceAccessType::CopyDest | ResourceAccessType::RaytracingAccelerationStructureWrite);
		const ResourceAccessType all = static_cast<ResourceAccessType>(writes
			| ResourceAccessType::VertexBuffer | ResourceAccessType::ConstantBuffer | ResourceAccessType::IndexBuffer
			| ResourceAccessType::DepthRead | ResourceAccessType::ShaderResource | ResourceAccessType::IndirectArgument
			| ResourceAccessType::CopySource | ResourceAccessType::RaytracingAccelerationStructureRead);
		return GlobalBarrier{ ResourceSyncState::All, ResourceSyncState::All, writes, all };
	}

	// Batch to submit in one call
	struct BarrierBatch {
		Span<TextureBarrier> textures{};
		Span<BufferBarrier>  buffers{};
		Span<GlobalBarrier>  globals{};
	};

	struct UavClearFloat {
		float v[4];
		UavClearFloat() noexcept : v{ 0.f, 0.f, 0.f, 0.f } {}
		// from C array of exactly 4 floats
		template<std::size_t N>
		constexpr UavClearFloat(const float(&rgba)[N]) noexcept {
			static_assert(N == 4, "UavClearFloat expects exactly 4 floats");
			for (std::size_t i = 0; i < 4; ++i) v[i] = rgba[i];
		}

		// from std::array<float,4>
		constexpr UavClearFloat(const std::array<float, 4>& a) noexcept
			: v{ a[0], a[1], a[2], a[3] } {
		}
	};

	struct UavClearUint {
		uint32_t v[4];
		UavClearUint() noexcept : v{ 0, 0, 0, 0 } {}
		// from C array of exactly 4 uint32_t
		template<std::size_t N>
		constexpr UavClearUint(const uint32_t(&rgba)[N]) noexcept {
			static_assert(N == 4, "UavClearUint expects exactly 4 uint32_t");
			for (std::size_t i = 0; i < 4; ++i) v[i] = rgba[i];
		}
		// from std::array<uint32_t,4>
		constexpr UavClearUint(const std::array<uint32_t, 4>& a) noexcept
			: v{ a[0], a[1], a[2], a[3] } {
		}
	};

	struct TextureCopyRegion {
		ResourceHandle texture{};
		uint32_t mip = 0;
		uint32_t arraySlice = 0;     // face for cubemaps (0..5) or array element
		uint32_t x = 0, y = 0, z = 0;
		uint32_t width = 0, height = 0, depth = 1; // depth slices for 3D
	};

	struct BufferTextureCopy {
		ResourceHandle buffer{};
		uint64_t offset = 0;         // byte offset in buffer
		uint32_t rowPitch = 0;       // bytes (must satisfy backend's row alignment)
		uint32_t slicePitch = 0;     // bytes
	};

	// What kind of queries we support at the RHI level
	enum class QueryType : uint32_t {
		Timestamp,            // DX12: TIMESTAMP heap | Vulkan: VK_QUERY_TYPE_TIMESTAMP
		PipelineStatistics,   // DX12: PIPELINE_STATISTICS / *_STATISTICS1 | Vulkan: VK_QUERY_TYPE_PIPELINE_STATISTICS
		Occlusion             // DX12: OCCLUSION | Vulkan: VK_QUERY_TYPE_OCCLUSION
	};

	// Cross-API pipeline stats bitmask (request only what you need).
	// Backends will mask out unsupported bits; check capabilities at device create.
	enum PipelineStatBits : uint64_t {
		PS_IAVertices = 1ull << 0,
		PS_IAPrimitives = 1ull << 1,
		PS_VSInvocations = 1ull << 2,
		PS_GSInvocations = 1ull << 3,
		PS_GSPrimitives = 1ull << 4,
		PS_CInvocations = 1ull << 5, // TessControl
		PS_CPrimitives = 1ull << 6, // TessControl output
		PS_EInvocations = 1ull << 7, // TessEval
		PS_PSInvocations = 1ull << 8,
		PS_CSInvocations = 1ull << 9,
		// Mesh/Task (DX12 PIPELINE_STATISTICS1; Vulkan requires VK_EXT_mesh_shader)
		PS_TaskInvocations = 1ull << 16,
		PS_MeshInvocations = 1ull << 17,
		PS_MeshPrimitives = 1ull << 18, // DX12 has MSPrimitives; Vulkan may not expose primitive count.
		PS_All = 0xFFFFFFFFFFFFFFFFull
	};
	enum class PipelineStatTypes : uint32_t {
		IAVertices,
		IAPrimitives,
		VSInvocations,
		GSInvocations,
		GSPrimitives,
		TSControlInvocations,   // a.k.a. HS
		TSEvaluationInvocations,// a.k.a. DS
		PSInvocations,
		CSInvocations,
		// Mesh/Task (DX12 *_STATISTICS1, Vulkan needs mesh shader extension)
		TaskInvocations,
		MeshInvocations,
		MeshPrimitives,
	};

	using PipelineStatsMask = uint64_t;

	// Query pool creation
	struct QueryPoolDesc {
		QueryType          type{};
		uint32_t           count = 0;         // total slots in the pool
		PipelineStatsMask  statsMask = 0;     // only for PipelineStatistics
		bool               requireAllStats = false; // if true and backend can’t support all bits -> Unsupported
	};

	struct QueryResultInfo {
		QueryType type{};
		uint32_t  count = 0;            // slots in the pool
		uint32_t  elementSize = 0;      // bytes per query result (native layout in the resolve buffer)
		uint32_t  elementAlignment = 8; // conservative; useful if you choose to pad
		// For timestamps/occlusion this is enough.
	};

	struct PipelineStatsFieldDesc {
		PipelineStatTypes field;
		uint32_t          byteOffset;   // offset within one element
		uint32_t          byteSize;     // usually 8 (u64 counters)
		bool              supported;    // false if backend can’t provide it
	};

	struct PipelineStatsLayout {
		QueryResultInfo   info;
		// Dense list; only supported fields included (or include all with supported=false)
		Span<PipelineStatsFieldDesc> fields;
	};

	// Convenience conversion for timestamps (RHI exposes a uniform "ticks per second")
	struct TimestampCalibration {
		uint64_t ticksPerSecond = 0; // DX12: queue->GetTimestampFrequency(); Vulkan: round(1e9 / timestampPeriod)
	};

	struct ResourceAllocationInfo {
		uint64_t offset;
		uint64_t alignment;
		uint64_t sizeInBytes;
		// Vulkan: the memory types in system RAM the resource can live in, a bit each. Some cards (NVIDIA before Turing) have one
		// type for buffers, one for colour images and one for each depth format. 0: any, or not known.
		uint32_t systemMemoryTypes = 0;
	};
	struct HeapProperties { HeapType type; };
	struct MemoryBudget { uint64_t budgetBytes; uint64_t usageBytes; };

	enum ResidencyPriority : uint32_t { // Same as D3D12_RESIDENCY_PRIORITY
		ResidencyPriorityMinimum = 0x28000000,
		ResidencyPriorityLow = 0x50000000,
		ResidencyPriorityNormal = 0x78000000,
		ResidencyPriorityHigh = 0xA0010000,
		ResidencyPriorityMaximum = 0xC8000000
	};

	enum class PageableKind : uint8_t {
		Resource,
		Heap,
		DescriptorHeap,
		QueryPool,   // maps to ID3D12QueryHeap
		Pipeline,    // maps to ID3D12PipelineState
	};

	struct PageableRef {
		PageableRef(const ResourceHandle& r) : kind(PageableKind::Resource), resource(r) {}
		PageableRef(const HeapHandle& h) : kind(PageableKind::Heap), heap(h) {}
		PageableRef(const DescriptorHeapHandle& d) : kind(PageableKind::DescriptorHeap), descHeap(d) {}
		PageableRef(const QueryPoolHandle& q) : kind(PageableKind::QueryPool), queryPool(q) {}
		PageableRef(const PipelineHandle& p) : kind(PageableKind::Pipeline), pipeline(p) {}

		PageableKind kind;
		union {
			ResourceHandle        resource;
			HeapHandle            heap;
			DescriptorHeapHandle  descHeap;
			QueryPoolHandle       queryPool;
			PipelineHandle        pipeline;
		};
	};

	struct ResidencyPriorityItem {
		PageableRef object;
		ResidencyPriority priority;
	};

#define DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT 65536ull // 64KB // DX12 default requirement
#define DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT 4194304ull // 4MB // DX12 requirement for MSAA textures
	// ---------------- POD wrappers + VTables ----------------
	class Device;       class Queue;       class CommandList;        class Swapchain;       class CommandAllocator;
	struct DeviceVTable; struct QueueVTable; struct CommandListVTable; struct SwapchainVTable; struct CommandAllocatorVTable;
	class Resource;      struct ResourceVTable;
	class QueryPool;    struct QueryPoolVTable;
	class Pipeline;     struct PipelineVTable;
	class WorkGraph;    struct WorkGraphVTable;
	class PipelineLayout; struct PipelineLayoutVTable;
	class CommandSignature; struct CommandSignatureVTable;
	class IndirectPipelineSet; struct IndirectPipelineSetVTable;
	class DescriptorHeap; struct DescriptorHeapVTable;
	class Sampler;     struct SamplerVTable;
	class Timeline;    struct TimelineVTable;
	class Heap;        struct HeapVTable;

	struct QueryPoolVTable {
		QueryResultInfo(*getQueryResultInfo)(QueryPool*) noexcept;
		PipelineStatsLayout(*getPipelineStatsLayout)(QueryPool*, PipelineStatsFieldDesc* outBuf, uint32_t outCap) noexcept;
		void (*setName)(QueryPool*, const char*) noexcept;
		uint32_t abi_version = 1;
	};
	class QueryPool {
	public:
		QueryPool() = default;
		explicit QueryPool(QueryPoolHandle h) : handle(h) {}
		void* impl{};
		const QueryPoolVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_QUERYPOOL_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		const QueryPoolHandle& GetHandle() const noexcept { return handle; }
		QueryResultInfo GetQueryResultInfo() noexcept { return vt->getQueryResultInfo(this); }
		PipelineStatsLayout GetPipelineStatsLayout(PipelineStatsFieldDesc* outBuf, uint32_t outCap) noexcept {
			return vt->getPipelineStatsLayout(this, outBuf, outCap);
		}
		void SetName(const char* n) noexcept { vt->setName(this, n); }
	private:
		QueryPoolHandle handle;
	};

	struct PipelineVTable {
		void (*setName)(Pipeline*, const char*) noexcept;
		uint32_t abi_version = 1;
	};
	// Defined in rhi_object_notes.h.
	namespace notes {
		inline void NoteView(DescriptorSlot, ResourceHandle, const SrvDesc&) noexcept;
		inline void NoteView(DescriptorSlot, ResourceHandle, const UavDesc&) noexcept;
		inline void NoteView(DescriptorSlot, ResourceHandle, const CbvDesc&) noexcept;
		inline void NoteView(DescriptorSlot, ResourceHandle, const RtvDesc&) noexcept;
		inline void NoteView(DescriptorSlot, ResourceHandle, const DsvDesc&) noexcept;
		inline void NoteSampler(DescriptorSlot) noexcept;
		inline void NoteName(ResourceHandle, const char*) noexcept;
		inline void NoteName(PipelineHandle, const char*) noexcept;
	}

	class Pipeline {
	public:
		Pipeline() = default;
		explicit Pipeline(PipelineHandle h) : handle(h) {}
		void* impl{};
		const PipelineVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_PIPELINE_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		const PipelineHandle& GetHandle() const noexcept { return handle; }
		void SetName(const char* n) noexcept {
			notes::NoteName(handle, n);
			vt->setName(this, n);
		}
	private:
		PipelineHandle handle;
	};

	struct WorkGraphVTable {
		void (*setName)(WorkGraph*, const char*) noexcept;
		uint64_t(*getRequiredScratchMemorySize)(WorkGraph*) noexcept;
		uint32_t abi_version = 1;
	};
	class WorkGraph {
	public:
		WorkGraph() = default;
		explicit WorkGraph(WorkGraphHandle h) : handle(h) {}
		void* impl{};
		const WorkGraphVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_WORKGRAPH_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		const WorkGraphHandle& GetHandle() const noexcept { return handle; }
		uint64_t GetRequiredScratchMemorySize() noexcept { return vt->getRequiredScratchMemorySize(this); }
		void SetName(const char* n) noexcept { vt->setName(this, n); }
	private:
		WorkGraphHandle handle;
	};

	struct PipelineLayoutVTable {
		void (*setName)(PipelineLayout*, const char*) noexcept;
		uint32_t abi_version = 1;
	};
	class PipelineLayout {
	public:
		PipelineLayout() = default;
		explicit PipelineLayout(PipelineLayoutHandle h) : handle(h) {}
		void* impl{};
		const PipelineLayoutVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_PIPELINELAYOUT_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		const PipelineLayoutHandle& GetHandle() const noexcept { return handle; }
		void SetName(const char* n) noexcept { vt->setName(this, n); }
	private:
		PipelineLayoutHandle handle;
	};

	struct CommandSignatureVTable {
		void (*setName)(CommandSignature*, const char*) noexcept;
		uint32_t abi_version = 1;
	};
	class CommandSignature {
	public:
		CommandSignature() = default;
		explicit CommandSignature(CommandSignatureHandle h) : handle(h) {}
		void* impl{};
		const CommandSignatureVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_COMMANDSIGNATURE_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		const CommandSignatureHandle& GetHandle() const noexcept { return handle; }
		void SetName(const char* n) noexcept { vt->setName(this, n); }
	private:
		CommandSignatureHandle handle;
	};

	struct IndirectPipelineSetVTable {
		void (*setName)(IndirectPipelineSet*, const char*) noexcept;
		uint32_t abi_version = 1;
	};
	class IndirectPipelineSet {
	public:
		IndirectPipelineSet() = default;
		explicit IndirectPipelineSet(IndirectPipelineSetHandle h) : handle(h) {}
		void* impl{};
		const IndirectPipelineSetVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_INDIRECTPIPELINESET_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		const IndirectPipelineSetHandle& GetHandle() const noexcept { return handle; }
		void SetName(const char* n) noexcept { vt->setName(this, n); }
	private:
		IndirectPipelineSetHandle handle;
	};

	struct DescriptorHeapVTable {
		void (*setName)(DescriptorHeap*, const char*) noexcept;
		uint32_t abi_version = 1;
	};

	class DescriptorHeap {
	public:
		DescriptorHeap() = default;
		explicit DescriptorHeap(DescriptorHeapHandle h) : handle(h) {}
		void* impl{};
		const DescriptorHeapVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_DESCRIPTORHEAP_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		DescriptorHeapHandle GetHandle() const noexcept { return handle; }
		void SetName(const char* n) noexcept { vt->setName(this, n); }
	private:
		DescriptorHeapHandle handle;
	};

	struct SamplerVTable {
		void (*setName)(Sampler*, const char*) noexcept;
		uint32_t abi_version = 1;
	};
	class Sampler {
	public:
		Sampler() = default;
		explicit Sampler(SamplerHandle h) : handle(h) {}
		void* impl{};
		const SamplerVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_SAMPLER_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		const SamplerHandle& GetHandle() const noexcept { return handle; }
		void SetName(const char* n) noexcept { vt->setName(this, n); }
	private:
		SamplerHandle handle;
	};

	struct TimelineVTable {
		uint64_t(*getCompletedValue)(Timeline*) noexcept;
		Result(*hostWait)(Timeline*, const uint64_t, uint32_t timeout_ms) noexcept; // blocks until reached or timeout
		void (*setName)(Timeline*, const char*) noexcept;
		uint32_t abi_version = 1;
		// abi_version 2. Sets the timeline to the value from the CPU. GPU waits for it may be submitted before it.
		Result (*hostSignal)(Timeline*, uint64_t value) noexcept = nullptr;
	};
	class Timeline {
	public:
		Timeline() = default;
		explicit Timeline(TimelineHandle h) : handle(h) {}
		void* impl{};
		const TimelineVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_TIMELINE_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		const TimelineHandle& GetHandle() const noexcept { return handle; }
		uint64_t GetCompletedValue() noexcept { return vt->getCompletedValue(this); }
		// WaitTimeout past timeout_ms, InvalidArgument for a destroyed timeline, a device error when the device was lost.
		Result HostWait(const uint64_t p, uint32_t timeout_ms = UINT32_MAX) noexcept { return vt->hostWait(this, p, timeout_ms); }
		void SetName(const char* n) noexcept { vt->setName(this, n); }
		/** @brief Signals the value from the CPU. Values must rise. Unsupported (older backend) when hostSignal is null. */
		Result HostSignal(uint64_t value) noexcept { return vt->hostSignal ? vt->hostSignal(this, value) : Result::Unsupported; }
	private:
		TimelineHandle handle;
	};

	// A queue's progress (Queue::Progress): the timeline every submission on the queue signals, and the value of the last
	// one. Everything submitted so far, a submission under way included, has completed once the timeline reaches `submitted`.
	struct QueueProgress {
		Timeline timeline;
		uint64_t submitted = 0;
	};

	struct HeapVTable {
		void (*setName)(Heap*, const char*) noexcept;
		uint32_t abi_version = 1;
	};
	class Heap {
	public:
		Heap() = default;
		explicit Heap(HeapHandle h) : handle(h) {}
		void* impl{};
		const HeapVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_HEAP_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		const HeapHandle& GetHandle() const noexcept { return handle; }
		void SetName(const char* n) noexcept { vt->setName(this, n); }
	private:
		HeapHandle handle;
	};

	/**
	 * @brief A run of a reserved buffer's tiles, and the memory it gets: one heap, from heapOffset on. An invalid heap takes the
	 * memory away. All three byte values are multiples of kBufferTileBytes.
	 */
	struct BufferTileRun {
		ResourceHandle buffer{};
		uint64_t offset = 0;
		uint64_t sizeBytes = 0;
		HeapHandle heap{};
		uint64_t heapOffset = 0;
	};
	inline constexpr uint64_t kBufferTileBytes = 64ull * 1024;

	struct QueueVTable {
		Result(*submit)(Queue*, Span<CommandList>, const SubmitDesc&) noexcept;
		Result(*signal)(Queue*, const TimelinePoint&) noexcept;
		Result(*wait)(Queue*, const TimelinePoint&) noexcept;
		void (*checkDebugMessages)(Queue*) noexcept;
		void (*setName)(Queue*, const char*) noexcept;
		Result(*initializeTracyGpuContext)(Queue*, const char*) noexcept;
		bool (*hasTracyGpuContext)(const Queue*) noexcept;
		void (*tracyGpuFrameBegin)(Queue*, CommandList*) noexcept;
		uint32_t abi_version = 3;
		// abi_version 4. After abi_version, so tables written for version 3 still initialize.
		QueueProgress(*progress)(const Queue*) noexcept = nullptr;
		// abi_version 5: tiles of reserved buffers.
		Result(*updateBufferTiles)(Queue*, const BufferTileRun&) noexcept = nullptr;
	};

	class Queue {
	public:
		Queue() = default;
		explicit Queue(QueueKind k, QueueHandle h = {}) : kind(k), queueHandle(h) {}
		void* impl{};
		const QueueVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_QUEUE_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		// Every wait and signal names a live timeline and a value other than 0 and UINT64_MAX, and a signal's value is above every value
		// submitted for its timeline before (on any queue, or by the host), earlier signals of the same call included. Otherwise
		// InvalidArgument, with no list run and nothing waited on or signalled. Vulkan does not check that the value rises on a timeline
		// opened from a D3D12 fence, which D3D12 signals too.
		Result Submit(Span<CommandList> lists, const SubmitDesc& s = {}) noexcept;
		// The value under the same rule.
		Result Signal(const TimelinePoint& p) noexcept;
		Result Wait(const TimelinePoint& p) noexcept;
		void CheckDebugMessages() noexcept;
		void SetName(const char* n) noexcept { vt->setName(this, n); }
		Result InitializeTracyGpuContext(const char* name = nullptr) noexcept {
			return vt->abi_version >= 3 && vt->initializeTracyGpuContext
				? vt->initializeTracyGpuContext(this, name)
				: Result::Unsupported;
		}
		bool HasTracyGpuContext() const noexcept {
			return vt->abi_version >= 3 && vt->hasTracyGpuContext && vt->hasTracyGpuContext(this);
		}
		void TracyGpuFrameBegin(CommandList& firstCommandList) noexcept {
			if (vt->abi_version >= 3 && vt->tracyGpuFrameBegin) vt->tracyGpuFrameBegin(this, &firstCommandList);
		}
		// What has been submitted to this queue, by any caller: an invalid timeline when nothing has been yet (or the backend has
		// no timelines). It doesn't wait for a submission another thread is making.
		QueueProgress Progress() const noexcept {
			return vt->abi_version >= 4 && vt->progress ? vt->progress(this) : QueueProgress{};
		}
		// Gives a run of a reserved buffer's tiles memory, or takes it away, in this queue's order: work submitted here later sees the
		// new tiles, work submitted here before the old ones. Other queues need a wait on a signal made after it. Taking memory away
		// needs every queue to be done with the tiles, and the heap may be freed only once this queue passed the update.
		// Memory that holds an acceleration structure must not be in another buffer's tiles at the same time, and its contents
		// end when its tiles are updated.
		Result UpdateBufferTiles(const BufferTileRun& run) noexcept {
			return vt->abi_version >= 5 && vt->updateBufferTiles ? vt->updateBufferTiles(this, run) : Result::Unsupported;
		}
		QueueKind GetKind() const noexcept { return kind; }
		QueueHandle GetQueueHandle() const noexcept { return queueHandle; }
	private:
		QueueKind kind{};
		QueueHandle queueHandle;
	};

	// What a present waits for: the queue that produced the frame and the timeline point its last submission signals. The
	// wait runs on the GPU. The present goes out on that queue. Vulkan's present returns without waiting for the
	// presentation engine: the next image is acquired on a thread of its own, or, without
	// vsync and a presentation layer, at its first use (SwapchainCaps::lateAcquire). The first read of CurrentImageIndex() or AcquirePoint() (else the next Present) makes or
	// waits for that acquire and orders it before the work that queue receives after the read, so read them only when the
	// frame's image is needed. Work on any other queue that touches the next back buffer waits on Swapchain::AcquirePoint() first.
	struct PresentSyncDesc {
		Queue queue;
		TimelinePoint wait{};
	};

	// The colour space a swapchain presents in. Each HDR colour space fixes the image format.
	enum class SwapchainColorSpace : uint8_t {
		// SDR: the format given at creation, sRGB transfer, BT.709 primaries. The default.
		SrgbNonlinear,
		// HDR10: R10G10B10A2_UNorm, BT.2020 primaries, SMPTE ST 2084 (PQ) transfer.
		Hdr10St2084,
		// scRGB: R16G16B16A16_Float, BT.709 primaries, linear. 1.0 is 80 nits.
		ScRgbLinear,
	};

	// HDR mastering metadata for the display. Chromaticities are CIE 1931 xy, luminances are in nits. The defaults
	// describe a BT.2020 1000-nit master.
	struct HdrMetadata {
		float redPrimary[2]{ 0.708f, 0.292f };
		float greenPrimary[2]{ 0.170f, 0.797f };
		float bluePrimary[2]{ 0.131f, 0.046f };
		float whitePoint[2]{ 0.3127f, 0.3290f };
		float maxLuminance = 1000.0f;
		float minLuminance = 0.001f;
		float maxContentLightLevel = 1000.0f;
		float maxFrameAverageLightLevel = 400.0f;
	};

	// A swapchain to create. A presentation layer is a swap chain that wraps BasicRHI's and replaces its images and its
	// presents (a frame generation swap chain made through Streamline: FidelityFX's or DLSS-G's).
	struct SwapchainDesc {
		void* hwnd = nullptr;
		uint32_t width = 0;
		uint32_t height = 0;
		// The SDR format. An HDR colour space fixes its own (see SwapchainColorSpace).
		Format format = Format::Unknown;
		uint32_t bufferCount = 0;
		bool allowTearing = false;
		// The colour space the swapchain is created in. Unsupported when the output cannot show it.
		SwapchainColorSpace colorSpace = SwapchainColorSpace::SrgbNonlinear;
		// A presentation layer may wrap this swapchain. Vulkan: no pNext chain at create or present, no present mode switch
		// in a present (a vsync change recreates and returns ModeChanged), and a recreation destroys the old swapchain
		// before it creates the new one. D3D12: the images come from the Streamline proxy swapchain, and the images, the
		// waitable object and the current index are read again after every create and resize.
		bool presentationLayer = false;
	};

	// What a swapchain can do on its device and output.
	struct SwapchainCaps {
		// Present(vsync = false) may tear: the swapchain was created with allowTearing and the platform supports it.
		bool tearing = false;
		// Present can change vsync from one call to the next without recreating the swapchain (D3D12; Vulkan with
		// VK_EXT_swapchain_maintenance1). Without it, a change recreates the swapchain and Present returns ModeChanged.
		bool presentModeSwitch = false;
		// WaitForPresent waits for the display (Vulkan VK_KHR_present_wait). Without it, WaitForPresent is Unsupported.
		bool presentWait = false;
		// SetHdrMetadata reaches the display.
		bool hdrMetadata = false;
		// Created with SwapchainDesc::presentationLayer.
		bool presentationLayer = false;
		// The next image is acquired at its first use, not right after a present (Vulkan without vsync).
		bool lateAcquire = false;
		// The present mode of the last present, as the API names it.
		const char* presentMode = "";
	};

	struct ResourceVTable {
		void (*map)(Resource*, void** data, uint64_t offset, uint64_t size) noexcept;
		void (*unmap)(Resource*, uint64_t writeOffset, uint64_t writeSize) noexcept;
		void (*setName)(Resource*, const char*) noexcept;
		uint32_t abi_version = 1;
	};
	class Resource {
	public:
		Resource() = default;
		explicit Resource(ResourceHandle h, bool isTexture = false) : handle(h), isTexture(isTexture) {}
		void* impl{}; // backend wrap (owns Handle32)
		const ResourceVTable* vt{}; // vtable
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_RESOURCE_ABI_MIN;
		}
		bool IsTexture() const noexcept { return isTexture; }
		const ResourceHandle& GetHandle() const noexcept { return handle; }
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; } // Naming
		inline void Map(void** data, uint64_t offset = 0, uint64_t size = ~0ull) noexcept { vt->map(this, data, offset, size); }
		inline void Unmap(uint64_t writeOffset, uint64_t writeSize) noexcept { vt->unmap(this, writeOffset, writeSize); }
		inline void SetName(const char* n) noexcept {
			notes::NoteName(handle, n);
			vt->setName(this, n);
		}
	private:
		ResourceHandle handle;
		bool isTexture = false;
	};

	class AccelerationStructure;
	struct AccelerationStructureVTable {
		void (*setName)(AccelerationStructure*, const char*) noexcept;
		uint32_t abi_version = 1;
	};
	class AccelerationStructure {
	public:
		AccelerationStructure() = default;
		explicit AccelerationStructure(AccelerationStructureHandle h) : handle(h) {}
		void* impl{};
		const AccelerationStructureVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_ACCELERATION_STRUCTURE_ABI_MIN;
		}
		const AccelerationStructureHandle& GetHandle() const noexcept { return handle; }
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		inline void SetName(const char* n) noexcept { if (vt && vt->setName) vt->setName(this, n); }
	private:
		AccelerationStructureHandle handle{};
	};

	struct UavClearInfo {
		DescriptorSlot shaderVisible;   // SRV/UAV heap, shader-visible; REQUIRED on DX12
		DescriptorSlot cpuVisible;      // SRV/UAV heap, non shader-visible; REQUIRED on DX12
		Resource resource;        // the resource whose UAV is being cleared. Stores Resource instead of a handle because the backend may need to know if it's a buffer or texture. TODO: better solution?
	};


	struct CopyableFootprint {
		uint64_t offset;      // byte offset in the staging buffer
		uint32_t rowPitch;    // bytes per row (D3D12 is 256B aligned)
		uint32_t width;       // texels in X for the subresource
		uint32_t height;      // texels in Y for the subresource
		uint32_t depth;       // slices for 3D, else 1
	};

	struct FootprintRangeDesc {
		ResourceHandle texture{};
		uint32_t firstMip{ 0 };
		uint32_t mipCount{ 1 };
		uint32_t firstArraySlice{ 0 };
		uint32_t arraySize{ 1 };
		uint32_t firstPlane{ 0 };  // 0 for non-planar
		uint32_t planeCount{ 1 };  // 1 for non-planar
		uint64_t baseOffset{ 0 };  // starting byte offset into the (readback/upload) buffer
	};

	struct CopyableFootprintsInfo {
		uint32_t count{ 0 };     // number of footprints written
		uint64_t totalBytes{ 0 }; // total size from baseOffset that needs to be allocated
	};

	struct BufferTextureCopyFootprint {
		ResourceHandle texture;
		ResourceHandle buffer;

		uint32_t mip;
		uint32_t arraySlice;
		uint32_t x = 0, y = 0, z = 0;   // usually 0 for full-subresource copies

		// Placed footprint coming from Device::GetCopyableFootprints:
		CopyableFootprint footprint;

		// The plane of a depth-stencil texture: 0 is depth, 1 is stencil. A depth plane's texels are 2 bytes (D16) or 4 bytes
		// (D24, with depth in the low 24 bits, and D32); a stencil plane's are 1 byte. Ignored for colour textures.
		uint32_t plane = 0;
	};

	enum class MemorySegmentGroup : uint32_t { Local, NonLocal, Count };

	struct VideoMemoryInfo {
		uint64_t budgetBytes = 0;                  // OS budget for this segment group
		uint64_t currentUsageBytes = 0;            // current usage
		uint64_t availableForReservationBytes = 0; // how much can be reserved
		uint64_t currentReservationBytes = 0;      // current reservation level
		// Vulkan: the usage of a heap in the group reached its budget. AMD's driver clamps usage to the budget, so the real
		// usage can be higher: usage minus the caller's own allocations is not a reliable count of other memory then.
		bool usageAtBudget = false;
	};

	/**
	 * @brief One driver memory free waiting in the device's deferred free queue (Device::SetDeferredFrees), as a chooser sees it.
	 * `site` is a short name of what made the memory ("Buffer", "Heap", "RootConstants", ...); `name` the debug name, may be empty.
	 */
	struct DeferredFreeEntryView {
		uint64_t bytes = 0;
		uint64_t epoch = 0;   // Device::SetDeferredEpoch's value when the free was queued
		MemorySegmentGroup group = MemorySegmentGroup::Local;
		const char* site = "";
		const char* name = "";
	};
	/** @brief The deferred free queue's state. Counters are totals since the device was made. */
	struct DeferredFreeStats {
		uint32_t count = 0;
		uint64_t bytes[2]{};       // queued bytes per MemorySegmentGroup
		uint64_t oldestEpoch = 0;  // the oldest queued entry's epoch; 0 when the queue is empty
		uint64_t queued = 0;       // frees queued
		uint64_t freed = 0;        // frees done from the queue
		uint64_t inlineFreed = 0;  // frees done where they happened (queue off, or teardown)
	};
	struct DeferredFreeResult {
		uint64_t bytes = 0;  // 0: nothing freed
		double ms = 0.0;     // how long the driver call took
		const char* site = "";
	};
	/**
	 * @brief Picks the next entry to free: an index into `entries` (oldest first), or -1 to stop. Called under the queue's lock:
	 * it must not call back into the device.
	 */
	using DeferredFreeChooser = int32_t (*)(void* ctx, const DeferredFreeEntryView* entries, uint32_t count) noexcept;

	/** @brief What became of the on-disk pipeline cache when the device opened it. */
	enum class PipelineCacheLoadResult : uint32_t {
		Off,         // no cache path: pipelines are compiled every run
		Empty,       // no file yet: the cache starts empty and is written on save
		Loaded,      // the file matched this device and driver
		Stale,       // the file is for another device or driver: it was ignored and is replaced on save
		Corrupt,     // the file is damaged or truncated: it was ignored and is replaced on save
		Unsupported, // the backend or driver has no pipeline cache
	};

	/** @brief Counters of the on-disk pipeline cache (Device::GetPipelineCacheStats). */
	struct PipelineCacheStats {
		PipelineCacheLoadResult load = PipelineCacheLoadResult::Off;
		// Pipelines the cache served without a compile, and those it had to compile. Vulkan counts a hit when the driver
		// reports one (VK_EXT_pipeline_creation_feedback); a driver that reports nothing counts every pipeline as a miss.
		uint64_t hits = 0;
		uint64_t misses = 0;
		uint64_t loadedBytes = 0; // payload read from the file
		uint64_t savedBytes = 0;  // payload of the last save
		uint32_t saves = 0;
		uint32_t unchangedSaves = 0;  // saves that left the file alone: the payload was the one it holds
		uint64_t skippedBytes = 0;    // a file over its size cap, not read: the next save replaces it with this session's pipelines
		// Vulkan's pipeline binary store (VK_KHR_pipeline_binary, beside the cache file): pipelines of the lowered binding models
		// made from stored driver binaries, with no shader lowering and no compile. Off on other backends and devices.
		PipelineCacheLoadResult binaryLoad = PipelineCacheLoadResult::Off;
		uint64_t binaryHits = 0;      // pipelines made from stored binaries
		uint64_t binaryMisses = 0;    // pipelines built in full, their binaries then stored
		uint64_t binaryStored = 0;    // entries added this session
		uint64_t binaryPruned = 0;    // entries the last save left out (unused for several sessions)
		uint64_t binaryEntries = 0;   // entries held now
		uint64_t binaryLoadedBytes = 0;
		uint64_t binarySavedBytes = 0;
		// Changes since the store was opened (entries added, loaded entries used for the first time): a save writes the store
		// when this moved. Callers that save when `misses` moves should watch this too.
		uint64_t binaryChanges = 0;
		// Time spent in the driver's pipeline creation calls made through the cache, split as `hits` and `misses` are, and the
		// slowest single call. Calls of several threads add up, so the totals can exceed the wall time.
		uint64_t hitNanoseconds = 0;
		uint64_t missNanoseconds = 0;
		uint64_t slowestNanoseconds = 0;
	};

	/** @brief What an optimally tiled texture of a format can be used as (FormatSupport::usage). */
	enum FormatUsage : uint32_t {
		FU_None = 0,
		FU_ShaderResource = 1 << 0,
		FU_UnorderedAccess = 1 << 1,
		FU_RenderTarget = 1 << 2,
		FU_DepthStencil = 1 << 3,
		FU_UnorderedLoad = 1 << 4,  // a shader can also read its unordered access view, without the view's format in the shader
	};

	/**
	 * @brief How the device stores and reads a format (Device::QueryFormatSupport).
	 *
	 * A backend may store a format in another one the device supports, as DXVK does: Vulkan stores DXGI's A8 as R8 where
	 * VK_FORMAT_A8_UNORM_KHR cannot be sampled, stored and rendered to, and the D24 family as D32S8 where D24S8 is no depth
	 * attachment, and B4G4R4A4 as VK_FORMAT_B4G4R4A4_UNORM_PACK16, whose channels sit elsewhere. The backend applies the substitute everywhere the format is named (resources, views, attachments, pipelines),
	 * and its shader resource views add srvSwizzle (also B8G8R8X8's alpha of one), so a shader reads what the format would give.
	 * Views that cannot swizzle (unordered access, render target) of a format stored with its channels moved are refused.
	 */
	struct FormatSupport {
		// FormatUsage bits: what a texture of the format can be, the substitute and its swizzle included.
		uint32_t usage = FU_None;
		// The format it is stored in, or Unknown when it is stored as itself. The format itself when only the channels' places differ.
		Format storedAs = Format::Unknown;
		// The swizzle its shader resource views add, in SrvDesc::componentMapping's encoding (0: none). A view's own mapping
		// selects from the format's channels; this one then makes those channels from the stored ones.
		ComponentMapping srvSwizzle = 0;
		// The backend's value for the stored format (a VkFormat, a DXGI_FORMAT): 0 when the device has none for it.
		uint32_t backendFormat = 0;
	};

#if BASICRHI_ENABLE_MEMORY_TAP
	struct MemoryDescriptor;
#endif
	struct CommandListVTable {
		void (*end)(CommandList*) noexcept;
		void (*recycle)(CommandList*, const CommandAllocator& alloc) noexcept;
		void (*beginPass)(CommandList*, const PassBeginInfo&) noexcept;
		void (*endPass)(CommandList*) noexcept;
		void (*barriers)(CommandList*, const BarrierBatch&) noexcept;
		void (*bindLayout)(CommandList*, PipelineLayoutHandle) noexcept;
		void (*bindPipeline)(CommandList*, PipelineHandle) noexcept;
		void (*setVertexBuffers)(CommandList*, uint32_t startSlot, uint32_t numViews, VertexBufferView* pBufferViews) noexcept;
		void (*setIndexBuffer)(CommandList*, const IndexBufferView& v) noexcept;
		void (*draw)(CommandList*, uint32_t vtxCount, uint32_t instCount, uint32_t firstVtx, uint32_t firstInst) noexcept;
		void (*drawIndexed)(CommandList*, uint32_t idxCount, uint32_t instCount, uint32_t firstIdx, int32_t vtxOffset, uint32_t firstInst) noexcept;
		void (*dispatch)(CommandList*, uint32_t x, uint32_t y, uint32_t z) noexcept;
		void (*buildAccelerationStructures)(CommandList*, const AccelerationStructureBuildDesc*, uint32_t) noexcept;
		void (*copyAccelerationStructure)(CommandList*, const AccelerationStructureCopyDesc&) noexcept;
		void (*writeAccelerationStructureProperties)(CommandList*, const AccelerationStructurePropertiesDesc&) noexcept;
		void (*traceRays)(CommandList*, const RayTracingDispatchDesc&) noexcept;
		void (*traceRaysIndirect)(CommandList*, const RayTracingDispatchIndirectDesc&) noexcept;
		void (*executeIndirectRtasOperations)(CommandList*, const RayTracingRtasOperationDesc*, uint32_t) noexcept;
		void (*buildOpacityMicromapArrays)(CommandList*, const RayTracingOpacityMicromapArrayBuildDesc*, uint32_t) noexcept;
		void (*clearRenderTargetViewBySlot)(CommandList*, DescriptorSlot, const ClearValue&) noexcept;
		void (*clearDepthStencilViewBySlot)(CommandList*, DescriptorSlot,
			bool clearDepth, bool clearStencil,
			float depth, uint8_t stencil) noexcept;
		void (*executeIndirect)(CommandList*,
			CommandSignatureHandle sig,
			ResourceHandle argumentBuffer, uint64_t argumentOffset,
			ResourceHandle countBuffer, uint64_t countOffset,
			uint32_t   maxCommandCount) noexcept;
		void (*setDescriptorHeaps)(CommandList*, DescriptorHeapHandle cbvSrvUav, std::optional<DescriptorHeapHandle> sampler) noexcept;
		void (*clearUavUint)(CommandList*, const UavClearInfo&, const UavClearUint&) noexcept;
		void (*clearUavFloat)(CommandList*, const UavClearInfo&, const UavClearFloat&) noexcept;
		void (*copyTextureToBuffer)(CommandList*, const BufferTextureCopyFootprint&) noexcept;
		void (*copyBufferToTexture)(CommandList*, const BufferTextureCopyFootprint&) noexcept;
		void (*copyTextureRegion)(CommandList*, const TextureCopyRegion&, const TextureCopyRegion&) noexcept;
		void (*copyBufferRegion)(CommandList*, ResourceHandle dst, uint64_t dstOffset, ResourceHandle src, uint64_t srcOffset, uint64_t numBytes) noexcept;
		void (*writeTimestamp)(CommandList*, QueryPoolHandle, uint32_t index, Stage stageHint) noexcept; // Timestamp: writes at 'index' (stage ignored on DX12, used on Vulkan)
		void (*beginQuery)(CommandList*, QueryPoolHandle, uint32_t index) noexcept; // Begin/End for occlusion & pipeline stats (no-op for timestamps)
		void (*endQuery)  (CommandList*, QueryPoolHandle, uint32_t index) noexcept;
		void (*resolveQueryData)(CommandList*, QueryPoolHandle, uint32_t firstQuery, uint32_t queryCount,
			ResourceHandle dstBuffer, uint64_t dstOffsetBytes) noexcept; // Resolve to a buffer; always 64-bit results (matches both APIs)
		void (*resetQueries)(CommandList*, QueryPoolHandle, uint32_t firstQuery, uint32_t queryCount) noexcept; // Vulkan requires resets before reuse; DX12 can no-op this.
		void (*pushConstants)(CommandList*, ShaderStage stages,
			uint32_t set, uint32_t binding,
			uint32_t dstOffset32, uint32_t num32,
			const void* data) noexcept;
		void (*setPrimitiveTopology)(CommandList*, PrimitiveTopology) noexcept;
		void (*dispatchMesh)(CommandList*, uint32_t x, uint32_t y, uint32_t z) noexcept; // if supported by the backend
		void (*setWorkGraph)(CommandList*, const WorkGraphHandle& wg, const ResourceHandle& backingMemory, bool resetBackingMemory) noexcept; // if supported by the backend
		void (*dispatchWorkGraph)(CommandList*, const WorkGraphDispatchDesc& desc) noexcept; // if supported by the backend
		void (*setName)(CommandList*, const char*) noexcept;
		void (*setDebugInstrumentationContext)(CommandList*, const char* passName, const char* techniquePath) noexcept;
		Result(*beginTracyGpuZone)(CommandList*, const Queue&, const char*) noexcept;
		void (*endTracyGpuZone)(CommandList*) noexcept;
		uint32_t abi_version = 6;
		// Appended after the version field: older tables remain readable.
		Result (*endChecked)(CommandList*) noexcept = nullptr;
		// abi_version 7: debugger labels (Nsight, RenderDoc, PIX) for backends whose markers need the
		// backend's own dispatch (Vulkan's VK_EXT_debug_utils). rgba is 0..1; null when unsupported.
		void (*beginDebugLabel)(CommandList*, const float rgba[4], const char* name) noexcept = nullptr;
		void (*endDebugLabel)(CommandList*) noexcept = nullptr;
		void (*insertDebugLabel)(CommandList*, const float rgba[4], const char* name) noexcept = nullptr;
		// The explicit preprocess of a later ExecuteIndirect (CommandList::PreprocessIndirect); null where the backend has none.
		void (*preprocessIndirect)(CommandList*, CommandList& stateSource, CommandSignatureHandle sig,
			ResourceHandle argumentBuffer, uint64_t argumentOffset,
			ResourceHandle countBuffer, uint64_t countOffset,
			uint32_t maxCommandCount) noexcept = nullptr;
		// abi_version 8: secondary lists (Device::CreateSecondaryCommandList); null where the backend has none.
		Result (*beginSecondary)(CommandList*, const SecondaryInheritance&) noexcept = nullptr;
		void (*executeCommands)(CommandList*, Span<CommandList* const>) noexcept = nullptr;
		// abi_version 9: fixed-function state set while recording (CommandList::SetStencilRef and the calls after it).
		void (*setStencilRef)(CommandList*, uint32_t reference) noexcept = nullptr;
		void (*setBlendFactor)(CommandList*, const float rgba[4]) noexcept = nullptr;
		void (*setViewports)(CommandList*, Span<const Viewport>) noexcept = nullptr;
		void (*setScissors)(CommandList*, Span<const ScissorRect>) noexcept = nullptr;
#if BASICRHI_ENABLE_MEMORY_TAP
		void (*noteDescriptors)(CommandList*, Span<const MemoryDescriptor>) noexcept = nullptr;  // rhi::NoteDescriptors
#endif
	};

	class CommandList {
	public:
		CommandList() = default;
		explicit CommandList(CommandListHandle h) : handle(h) {}
		void* impl{};
		// Backends with stable object storage may cache the resolved record here.
		// This avoids re-entering a global handle registry for every command-list
		// recording call. The owning ObjectPtr still controls the record lifetime.
		void* backendState{};
		const CommandListVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_CL_ABI_MIN;
		}
		const CommandListHandle& GetHandle() const noexcept { return handle; }
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; backendState = nullptr; vt = nullptr; }
		void End() noexcept;
		bool SupportsCheckedEnd() const noexcept { return IsValid() && vt->abi_version >= 6 && vt->endChecked; }
		bool SupportsDebugLabels() const noexcept { return IsValid() && vt->abi_version >= 7 && vt->beginDebugLabel && vt->endDebugLabel && vt->insertDebugLabel; }
		bool SupportsSecondaryLists() const noexcept { return IsValid() && vt->abi_version >= 8 && vt->beginSecondary && vt->executeCommands; }
		Result EndChecked() noexcept;
		/**
		 * @brief Resets the list onto `ca` and, for a primary list, begins it. When `ca` is the allocator the list came
		 * from, only this list is reset. Several lists can then share one allocator, if it SupportsSharedLists. Any reset,
		 * recording or free of a list is externally synchronized with every other list of the same allocator. An allocator
		 * that does not SupportsSharedLists (D3D12) can also take a list from another allocator of the device. The list then
		 * leaves its previous allocator, so that reset is also synchronized with the previous allocator's lists.
		 */
		void Recycle(const CommandAllocator& ca) noexcept;
		void BeginPass(const PassBeginInfo& p) noexcept;
		void EndPass() noexcept;
		void Barriers(const BarrierBatch& b) noexcept;
		void BindLayout(PipelineLayoutHandle l) noexcept;
		void BindPipeline(PipelineHandle p) noexcept;
		void SetVertexBuffers(uint32_t startSlot, uint32_t numViews, VertexBufferView* pBufferViews) noexcept;
		void SetIndexBuffer(const IndexBufferView& v) noexcept;
		void Draw(uint32_t v, uint32_t i, uint32_t fv, uint32_t fi) noexcept;
		void DrawIndexed(uint32_t i, uint32_t inst, uint32_t firstIdx, int32_t vOff, uint32_t firstI) noexcept;
		void Dispatch(uint32_t x, uint32_t y, uint32_t z) noexcept;
		void BuildAccelerationStructures(const AccelerationStructureBuildDesc* descs, uint32_t count) noexcept;
		void CopyAccelerationStructure(const AccelerationStructureCopyDesc& desc) noexcept;
		void WriteAccelerationStructureProperties(const AccelerationStructurePropertiesDesc& desc) noexcept;
		void TraceRays(const RayTracingDispatchDesc& desc) noexcept;
		void TraceRaysIndirect(const RayTracingDispatchIndirectDesc& desc) noexcept;
		void ExecuteIndirectRtasOperations(const RayTracingRtasOperationDesc* descs, uint32_t count) noexcept;
		// Builds OMM arrays (see RayTracingOpacityMicromapArrayBuildDesc). Before a CLAS/BLAS build reads the result, barrier the
		// array's buffer BuildRaytracingAccelerationStructure/RaytracingAccelerationStructureWrite -> same sync/RaytracingAccelerationStructureRead.
		void BuildOpacityMicromapArrays(const RayTracingOpacityMicromapArrayBuildDesc* descs, uint32_t count) noexcept;
		void ClearRenderTargetView(DescriptorSlot s, const ClearValue& c) noexcept;
		void ClearDepthStencilView(DescriptorSlot s, bool clearDepth, bool clearStencil, float depth, uint8_t stencil) noexcept;
		void ExecuteIndirect(CommandSignatureHandle sig,
			ResourceHandle argBuf, uint64_t argOff,
			ResourceHandle cntBuf, uint64_t cntOff,
			uint32_t maxCount) noexcept;
		/**
		 * @brief Preprocesses a later ExecuteIndirect of this list - the same signature, buffers, offsets and maxCount -
		 * outside any pass, so that the execution only runs the generated commands. The signature must have been created
		 * with explicitPreprocess.
		 *
		 * stateSource supplies the state the preprocess is generated for, which the execution must have bound identically:
		 * a recording list that is never submitted, with the execution's pass begun and its layout, push data and dynamic
		 * state set. The signature's initial pipeline, and this list's descriptor heaps when stateSource has none, are
		 * bound on it here. Record every preprocess of a pass before it: their results become visible at this list's next
		 * BeginPass. The arguments must not change in between. A no-op where the backend has no explicit preprocess (D3D12).
		 */
		void PreprocessIndirect(CommandList& stateSource, CommandSignatureHandle sig,
			ResourceHandle argBuf, uint64_t argOff,
			ResourceHandle cntBuf, uint64_t cntOff,
			uint32_t maxCount) noexcept;
		void SetDescriptorHeaps(DescriptorHeapHandle cbvSrvUav, std::optional<DescriptorHeapHandle> sampler) noexcept;
		/**
		 * @brief Begins recording a secondary list (Device::CreateSecondaryCommandList) for the pass `inheritance` describes.
		 * Call it after Recycle(allocator), on every use including the first; End() ends it as usual. Inside a secondary that
		 * continues a pass only pass-scoped commands are valid (binds, push data, draws, ExecuteIndirect): a barrier, clear,
		 * copy, query reset or resolve, BeginPass or EndPass fails the list, which End then reports. One recorded without
		 * insideRendering takes the commands valid outside a pass instead.
		 */
		Result BeginSecondary(const SecondaryInheritance& inheritance) noexcept {
			return SupportsSecondaryLists() ? vt->beginSecondary(this, inheritance) : Result::Unsupported;
		}
		/**
		 * @brief Executes ended secondary lists, in order: inside a pass begun with PassContents::SecondaryLists (Vulkan; on
		 * D3D12 inside any pass, as ExecuteBundle), or outside any pass for those recorded without insideRendering. Everything the
		 * executing list had bound - pipeline, heaps, push data, dynamic state - is undefined afterwards: rebind before recording
		 * further work on it. A secondary cannot execute secondaries. Vulkan then binds a placeholder buffer as every vertex
		 * buffer and as the index buffer (after EndPass when executed inside a pass), because some drivers keep the bindings from
		 * before the secondaries and drop a rebind of the same buffer. Secondaries that continue the rendering of a buffer
		 * wrapped with AdoptCommandBuffer run in its owner's pass, so binding after them is left to the owner.
		 */
		void ExecuteCommands(Span<CommandList* const> lists) noexcept;
		/**
		 * @brief Sets the stencil reference value that pipelines with DepthStencilState::stencilEnable compare and write.
		 * Both faces use it, as OMSetStencilRef does. A list (and each secondary) starts at 0, and the value holds across
		 * pipeline binds, passes and ExecuteCommands until it is set again. Valid inside and outside a pass.
		 */
		void SetStencilRef(uint32_t reference) noexcept;
		/**
		 * @brief Sets the constant that BlendFactor::BlendFactor and InvBlendFactor read, as OMSetBlendFactor does.
		 * A list (and each secondary) starts at {1, 1, 1, 1}, D3D11's default, and the value holds across pipeline binds,
		 * passes and ExecuteCommands until it is set again. Valid inside and outside a pass.
		 */
		void SetBlendFactor(const float rgba[4]) noexcept;
		/**
		 * @brief Sets viewports 0..n-1 (Viewport: D3D's convention on every backend). BeginPass and BeginSecondary set
		 * viewport 0 to the render area; this replaces it for the draws after it, inside the pass. More than one needs
		 * FixedFunctionFeatureInfo::maxViewports and pipelines with RasterState::viewportCount to match; more than the
		 * device supports fails the list. D3D12 bundles cannot set viewports: in a secondary this needs
		 * FixedFunctionFeatureInfo::secondaryViewportScissor (Vulkan only), and fails the list without it.
		 */
		void SetViewports(Span<const Viewport> viewports) noexcept;
		/**
		 * @brief Sets scissors 0..n-1, as SetViewports sets viewports. Scissoring is always on, on both backends. In a
		 * secondary it needs FixedFunctionFeatureInfo::secondaryViewportScissor, as SetViewports.
		 */
		void SetScissors(Span<const ScissorRect> scissors) noexcept;
		void ClearUavUint(const UavClearInfo& u, const UavClearUint& v) noexcept;
		void ClearUavFloat(const UavClearInfo& u, const UavClearFloat& v) noexcept;
		void CopyTextureToBuffer(const BufferTextureCopyFootprint& r) noexcept;
		void CopyBufferToTexture(const BufferTextureCopyFootprint& r) noexcept;
		void CopyTextureRegion(const TextureCopyRegion& dst, const TextureCopyRegion& src) noexcept;
		void CopyBufferRegion(ResourceHandle dst, uint64_t dstOffset, ResourceHandle src, uint64_t srcOffset, uint64_t numBytes) noexcept;
		// Vulkan: a query must be reset (ResetQueries) before each write or begin, also when a kept recording runs again, and ResolveQueryData
		// waits on the GPU for every query it copies, so each must have been written. D3D12 needs neither; its ResetQueries does nothing.
		void WriteTimestamp(QueryPoolHandle p, uint32_t idx, Stage s) noexcept;
		void BeginQuery(QueryPoolHandle p, uint32_t idx) noexcept;
		void EndQuery(QueryPoolHandle p, uint32_t idx) noexcept;
		void ResolveQueryData(QueryPoolHandle p, uint32_t first, uint32_t count, ResourceHandle dst, uint64_t off) noexcept;
		void ResetQueries(QueryPoolHandle p, uint32_t first, uint32_t count) noexcept;
		void SetName(const char* n) noexcept;
		void PushConstants(ShaderStage stages,
			uint32_t set, uint32_t binding,
			uint32_t dstOffset32, uint32_t num32,
			const uint32_t* data) noexcept;
		void PushConstants(ShaderStage stages,
			uint32_t set, uint32_t binding,
			uint32_t dstOffset32, uint32_t num32,
			const float* data) noexcept;
		void SetPrimitiveTopology(PrimitiveTopology t) noexcept;
		void DispatchMesh(uint32_t x, uint32_t y, uint32_t z) noexcept;
		void SetWorkGraph(const WorkGraphHandle& wg, const ResourceHandle& backingMemory, bool resetBackingMemory) noexcept;
		void DispatchWorkGraph(const WorkGraphDispatchDesc& desc) noexcept;
		Result BeginTracyGpuZone(const Queue& queue, const char* name) noexcept {
			return vt->abi_version >= 5 && vt->beginTracyGpuZone
				? vt->beginTracyGpuZone(this, queue, name)
				: Result::Unsupported;
		}
		void EndTracyGpuZone() noexcept {
			if (vt->abi_version >= 5 && vt->endTracyGpuZone) vt->endTracyGpuZone(this);
		}

	private:
		CommandListHandle handle;
	};

	struct SwapchainVTable {
		uint32_t(*imageCount)(Swapchain*) noexcept;
		uint32_t(*currentImageIndex)(Swapchain*) noexcept;
		//ViewHandle(*rtv)(Swapchain*, uint32_t img) noexcept; // RTV per image
		ResourceHandle(*image)(Swapchain*, uint32_t img) noexcept; // texture handle per image
		Result(*present)(Swapchain*, bool vsync, const PresentSyncDesc* sync) noexcept; // Present
		Result(*resizeBuffers)(Swapchain*, uint32_t bufferCount, uint32_t w, uint32_t h, Format newFormat, uint32_t flags) noexcept;
		void (*setName)(Swapchain*, const char*) noexcept;
		uint32_t abi_version = 2;
		// abi_version 2. After abi_version, so tables written for version 1 still initialize.
		SwapchainCaps(*caps)(Swapchain*) noexcept = nullptr;
		bool (*isColorSpaceSupported)(Swapchain*, SwapchainColorSpace) noexcept = nullptr;
		Result(*setColorSpace)(Swapchain*, SwapchainColorSpace) noexcept = nullptr;
		SwapchainColorSpace(*colorSpace)(Swapchain*) noexcept = nullptr;
		Result(*setHdrMetadata)(Swapchain*, const HdrMetadata&) noexcept = nullptr;
		Result(*setMaximumFrameLatency)(Swapchain*, uint32_t frames) noexcept = nullptr;
		Result(*waitForFrameLatency)(Swapchain*, uint64_t timeoutNs) noexcept = nullptr;
		void* (*frameLatencyWaitableObject)(Swapchain*) noexcept = nullptr;
		uint64_t(*presentCount)(Swapchain*) noexcept = nullptr;
		Result(*waitForPresent)(Swapchain*, uint64_t presentId, uint64_t timeoutNs) noexcept = nullptr;
		// abi_version 3.
		TimelinePoint(*acquirePoint)(Swapchain*) noexcept = nullptr;
		// abi_version 4.
		void (*extent)(Swapchain*, uint32_t* width, uint32_t* height) noexcept = nullptr;
		// abi_version 5.
		Format(*format)(Swapchain*) noexcept = nullptr;
		// abi_version 6.
		Result(*resizeBuffersAfterFrames)(Swapchain*, uint32_t bufferCount, uint32_t w, uint32_t h, Format newFormat, uint32_t flags) noexcept = nullptr;
		// abi_version 7.
		Result(*imageStatus)(Swapchain*) noexcept = nullptr;
	};

	class Swapchain {
	public:
		Swapchain() = default;
		explicit Swapchain(SwapChainHandle handle) : handle(handle) {}
		void* impl{};
		const SwapchainVTable* vt{};
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_SC_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void reset() noexcept { impl = nullptr; vt = nullptr; }
		const SwapChainHandle& GetHandle() const noexcept { return handle; }

		inline uint32_t ImageCount() noexcept;
		/** @brief The image the next Present shows. Vulkan: the first read after a Present waits for the next image's acquire
		 * (PresentSyncDesc). Read it on the thread that presents. */
		inline uint32_t CurrentImageIndex() noexcept;
		/** @brief Ok when CurrentImageIndex names an image work may use. Otherwise why there is none (Vulkan: the last acquire
		 * failed): record nothing that touches an image, and call Present, which makes the swapchain again when it can. It
		 * waits as CurrentImageIndex does. D3D12: always Ok. */
		Result ImageStatus() noexcept { return vt->abi_version >= 7 && vt->imageStatus ? vt->imageStatus(this) : Result::Ok; }
		//inline ViewHandle RTV(uint32_t i) noexcept;
		inline ResourceHandle Image(uint32_t i) noexcept;
		/**
		 * @brief Presents the current image and acquires the next one. Frame pacing differs by backend. Vulkan: Present
		 * blocks until no more than SetMaximumFrameLatency presented frames are unfinished on the GPU. D3D12: Present does
		 * not block for latency; pace with WaitForFrameLatency (or FrameLatencyWaitableObject) before each frame.
		 * PresentOccluded: the window shows nothing (minimized), so nothing was shown and nothing paces the caller. It is no
		 * failure. Present again once the window has a client area.
		 * ModeChanged: the surface changed. Vulkan has made the images again when the old ones were out of date, and then their
		 * handles differ (Image). With the same handles they are the old ones, usable but no longer the best: resize.
		 */
		inline Result Present(bool vsync) noexcept;
		inline Result Present(bool vsync, const PresentSyncDesc& sync) noexcept;
		/// Vulkan: PresentOccluded, with the images as they were, while the window has no client area (minimized): images can only
		/// have the window's size. Ask again once it has one. SetColorSpace and ResizeBuffersAfterFrames do the same.
		/// Ok when the images are made, also when the window changed again meanwhile: ImageStatus is then ModeChanged. CreateSwapchain too.
		inline Result ResizeBuffers(uint32_t bufferCount, uint32_t w, uint32_t h, Format newFmt, uint32_t flags) noexcept {
			return vt->resizeBuffers ? vt->resizeBuffers(this, bufferCount, w, h, newFmt, flags) : Result::Unsupported;
		}
		/// ResizeBuffers without its wait for the whole device. The caller has waited for every frame that used the images (their
		/// copies and presents, on the queue the swapchain presents on), so work on other queues may still run. D3D12 then only
		/// releases and takes the images; Vulkan waits for the present queue and the presented frames. A backend without it runs
		/// ResizeBuffers, which waits for the device.
		inline Result ResizeBuffersAfterFrames(uint32_t bufferCount, uint32_t w, uint32_t h, Format newFmt, uint32_t flags) noexcept {
			if (vt->abi_version >= 6 && vt->resizeBuffersAfterFrames) return vt->resizeBuffersAfterFrames(this, bufferCount, w, h, newFmt, flags);
			return ResizeBuffers(bufferCount, w, h, newFmt, flags);
		}

		/// What this swapchain can do: tearing, vsync switching, present wait, HDR metadata.
		SwapchainCaps Caps() noexcept { return Has(vt->caps) ? vt->caps(this) : SwapchainCaps{}; }

		/// Whether the output can show this colour space. Hdr10St2084 or ScRgbLinear supported means the output has HDR on.
		bool IsColorSpaceSupported(SwapchainColorSpace colorSpace) noexcept {
			if (colorSpace == SwapchainColorSpace::SrgbNonlinear) return true;
			return Has(vt->isColorSpaceSupported) && vt->isColorSpaceSupported(this, colorSpace);
		}

		/// Switches the colour space, and with it the image format (see SwapchainColorSpace). It waits for the GPU and
		/// rebuilds the images like ResizeBuffers: read Image() again and recreate views afterwards. HDR metadata already
		/// set is sent again. Returns Unsupported when the output cannot show the colour space.
		Result SetColorSpace(SwapchainColorSpace colorSpace) noexcept {
			return Has(vt->setColorSpace) ? vt->setColorSpace(this, colorSpace) : Result::Unsupported;
		}

		/// The colour space the swapchain presents in.
		SwapchainColorSpace ColorSpace() noexcept {
			return Has(vt->colorSpace) ? vt->colorSpace(this) : SwapchainColorSpace::SrgbNonlinear;
		}

		/// Sends HDR mastering metadata to the display. It is kept and sent again after a resize or colour space change.
		Result SetHdrMetadata(const HdrMetadata& metadata) noexcept {
			return Has(vt->setHdrMetadata) ? vt->setHdrMetadata(this, metadata) : Result::Unsupported;
		}

		/// Limits how many presented frames may be outstanding; frames is at least 1. D3D12:
		/// IDXGISwapChain2::SetMaximumFrameLatency, which only WaitForFrameLatency enforces. Vulkan: Present returns only
		/// once no more than this many presented frames are unfinished on the GPU. The Vulkan default is 2.
		Result SetMaximumFrameLatency(uint32_t frames) noexcept {
			return Has(vt->setMaximumFrameLatency) ? vt->setMaximumFrameLatency(this, frames) : Result::Unsupported;
		}

		/// Blocks until another frame may start under the latency limit. Call it once per frame before the frame's CPU
		/// work, or never. D3D12 waits on the frame-latency waitable object. Vulkan waits until the frame that makes room
		/// has been presented (VK_KHR_present_wait) or, without present wait, has finished on the GPU. Returns WaitTimeout
		/// when timeoutNs passes first.
		Result WaitForFrameLatency(uint64_t timeoutNs = UINT64_MAX) noexcept {
			return Has(vt->waitForFrameLatency) ? vt->waitForFrameLatency(this, timeoutNs) : Result::Unsupported;
		}

		/// D3D12: the frame-latency waitable object, a HANDLE the swapchain owns (do not close it). Vulkan: nullptr.
		void* FrameLatencyWaitableObject() noexcept {
			return Has(vt->frameLatencyWaitableObject) ? vt->frameLatencyWaitableObject(this) : nullptr;
		}

		/// The number of successful presents. Present N, counting from 1, has present ID N.
		uint64_t PresentCount() noexcept { return Has(vt->presentCount) ? vt->presentCount(this) : 0; }

		/// Blocks until present presentId has reached the display (Caps().presentWait). Returns WaitTimeout when timeoutNs
		/// passes first, and Unsupported without present wait.
		Result WaitForPresent(uint64_t presentId, uint64_t timeoutNs = UINT64_MAX) noexcept {
			return Has(vt->waitForPresent) ? vt->waitForPresent(this, presentId, timeoutNs) : Result::Unsupported;
		}

		/**
		 * @brief The timeline point reached once the current image (CurrentImageIndex) is acquired: Queue::Wait on it
		 * before the first work that touches the image on a queue other than the one that presented last. That queue is
		 * ordered already. Read it again after every Present, ResizeBuffers and SetColorSpace. Vulkan: the acquire's wait
		 * batch signals it. D3D12: value 0 (nothing to wait on); DXGI orders the back buffer on the swapchain's queue, so
		 * work on another queue waits on that queue instead.
		 */
		TimelinePoint AcquirePoint() noexcept {
			return vt->abi_version >= 3 && vt->acquirePoint ? vt->acquirePoint(this) : TimelinePoint{};
		}

		/**
		 * @brief The size of the images, which can differ from the size asked for. Vulkan: the surface's current extent
		 * when the images were made, so a window that changed size since the request gives images of the new size. Read
		 * it again after every Present, ResizeBuffers and SetColorSpace. Returns false when the backend cannot say.
		 */
		bool Extent(uint32_t& width, uint32_t& height) noexcept {
			if (vt->abi_version < 4 || !vt->extent) return false;
			vt->extent(this, &width, &height);
			return true;
		}

		/**
		 * @brief The images' format, which can differ from the one asked for: Vulkan takes an 8-bit UNORM format when the
		 * surface has no SrgbNonlinear entry for the requested one (NVIDIA's X11 at 24-bit depth offers no 10-bit format),
		 * and the HDR colour spaces fix their own. Read it again after every ResizeBuffers and SetColorSpace. Unknown when
		 * the backend cannot say.
		 */
		Format ImageFormat() noexcept {
			return vt->abi_version >= 5 && vt->format ? vt->format(this) : Format::Unknown;
		}
	private:
		// A version 2 entry the backend filled in.
		template<class Fn> bool Has(Fn fn) const noexcept { return vt->abi_version >= 2 && fn != nullptr; }
		SwapChainHandle handle;
	};


	template<class TObject>
	class ObjectPtr;


	using CommandAllocatorPtr = ObjectPtr<CommandAllocator>;
	using CommandListPtr = ObjectPtr<CommandList>;
	using SwapchainPtr = ObjectPtr<Swapchain>;
	using ResourcePtr = ObjectPtr<Resource>;
	using AccelerationStructurePtr = ObjectPtr<AccelerationStructure>;
	using QueryPoolPtr = ObjectPtr<QueryPool>;
	using PipelinePtr = ObjectPtr<Pipeline>;
	using WorkGraphPtr = ObjectPtr<WorkGraph>;
	using PipelineLayoutPtr = ObjectPtr<PipelineLayout>;
	using CommandSignaturePtr = ObjectPtr<CommandSignature>;
	using IndirectPipelineSetPtr = ObjectPtr<IndirectPipelineSet>;
	using DescriptorHeapPtr = ObjectPtr<DescriptorHeap>;
	using TimelinePtr = ObjectPtr<Timeline>;
	using HeapPtr = ObjectPtr<Heap>;
	//using DevicePtr = ObjectPtr<Device>;

	struct DeviceDeletionContext;

	// One waiting thread, any number of notifying threads. Timelines and the
	// device must outlive this object. Wait may return on control wake or GPU
	// progress; callers recheck all completion conditions after every return.
	// Per-timeline requested values must not decrease between Wait calls.
	class CompletionWait {
	public:
		static constexpr uint32_t MaxTimelines = 63;
		virtual ~CompletionWait() = default;
		virtual uint64_t WakeVersion() const noexcept = 0;
		virtual Result Notify() noexcept = 0;
		virtual Result Wait(Span<TimelinePoint> points, uint64_t observedWake) noexcept = 0;
	};

	/**
	 * @brief What a host's own shaders and passes need of a device on top of what BasicRHI needs (Device::MissingRequiredFeatures).
	 * Each is a feature the host has no fallback for.
	 */
	struct DeviceRequirements {
		bool int64ShaderOps = false;    // 64-bit integers in shaders: Vulkan shaderInt64, D3D12 Int64ShaderOps
		bool depthClipDisable = false;  // rasterizer states with depth clipping off: Vulkan depthClamp (always there on D3D12)
	};

	struct DeviceVTable {
		Result(*createPipelineFromStream)(Device*, const PipelineStreamItem*, uint32_t, PipelinePtr&) noexcept;
		Result(*createWorkGraph)(Device*, const WorkGraphDesc&, WorkGraphPtr&) noexcept;
		Result(*createPipelineLayout)(Device*, const PipelineLayoutDesc&, PipelineLayoutPtr&) noexcept;
		Result(*createCommandSignature)(Device*, const CommandSignatureDesc&, PipelineLayoutHandle /*layoutOrNull*/, CommandSignaturePtr&) noexcept;
		Result(*createCommandAllocator)(Device*, QueueKind, CommandAllocatorPtr&) noexcept;
		Result(*createCommandList)(Device*, QueueKind, CommandAllocator, CommandListPtr&) noexcept;
		Result(*createSwapchain)(Device*, void*, uint32_t, uint32_t, Format, uint32_t, bool, SwapchainPtr&) noexcept;
		Result(*createDescriptorHeap)(Device*, const DescriptorHeapDesc&, DescriptorHeapPtr&) noexcept;

		Result(*createConstantBufferView)(Device*, DescriptorSlot, const ResourceHandle&, const CbvDesc&) noexcept;
		Result(*createShaderResourceView)(Device*, DescriptorSlot, const ResourceHandle&, const SrvDesc&) noexcept;
		Result(*createUnorderedAccessView)(Device*, DescriptorSlot, const ResourceHandle&, const UavDesc&) noexcept;
		Result(*createRenderTargetView)(Device*, DescriptorSlot, const ResourceHandle&, const RtvDesc&) noexcept;
		Result(*createDepthStencilView)(Device*, DescriptorSlot, const ResourceHandle&, const DsvDesc&) noexcept;
		Result(*createSampler)(Device*, DescriptorSlot, const SamplerDesc&) noexcept;
		Result(*createCommittedResource)(Device*, const ResourceDesc&, ResourcePtr&) noexcept;
		Result(*createTimeline)(Device*, uint64_t, const char*, bool shared, TimelinePtr&) noexcept;
		Result(*createHeap)(const Device*, const HeapDesc&, HeapPtr&) noexcept;
		Result(*createPlacedResource)(Device*, HeapHandle, uint64_t, const ResourceDesc&, ResourcePtr&) noexcept;
		Result(*createQueryPool)(Device*, const QueryPoolDesc&, QueryPoolPtr&) noexcept;
		Result(*getAccelerationStructurePrebuildInfo)(Device*, const AccelerationStructureBuildInputs&, AccelerationStructurePrebuildInfo*) noexcept;
		Result(*createAccelerationStructure)(Device*, const AccelerationStructureDesc&, AccelerationStructurePtr&) noexcept;
		uint64_t(*getAccelerationStructureDeviceAddress)(Device*, AccelerationStructureHandle) noexcept;
		uint64_t(*getBufferDeviceAddress)(Device*, GpuBufferAddress) noexcept;
		BufferViewRef(*getBufferViewRef)(Device*, GpuBufferAddress) noexcept;
		Result(*getRayTracingShaderGroupHandles)(Device*, PipelineHandle, uint32_t firstGroup, uint32_t groupCount, void* outData, uint32_t outDataBytes) noexcept;
		Result(*setRayTracingPipelineStackSize)(Device*, PipelineHandle, uint64_t stackSizeBytes) noexcept;
		Result(*getRayTracingAccelerationStructureOperationPrebuildInfo)(Device*, const RayTracingRtasOperationInputs&, RayTracingRtasPrebuildInfo*) noexcept;
		Result(*getOpacityMicromapArrayPrebuildInfo)(Device*, const RayTracingOpacityMicromapArrayInputs&, AccelerationStructurePrebuildInfo*) noexcept;

		void (*destroySampler)(DeviceDeletionContext*, SamplerHandle) noexcept;
		void (*destroyPipelineLayout)(DeviceDeletionContext*, PipelineLayoutHandle) noexcept;
		void (*destroyPipeline)(DeviceDeletionContext*, PipelineHandle) noexcept;
		void (*destroyWorkGraph)(DeviceDeletionContext*, WorkGraphHandle) noexcept;
		void (*destroyCommandSignature)(DeviceDeletionContext*, CommandSignatureHandle) noexcept;
		void (*destroyCommandAllocator)(DeviceDeletionContext*, CommandAllocator*) noexcept;
		void (*destroyCommandList)(DeviceDeletionContext*, CommandList*) noexcept;
		void (*destroySwapchain)(DeviceDeletionContext*, Swapchain*) noexcept;
		void (*destroyDescriptorHeap)(DeviceDeletionContext*, DescriptorHeapHandle) noexcept;
		void (*destroyBuffer)(DeviceDeletionContext*, ResourceHandle) noexcept;
		void (*destroyTexture)(DeviceDeletionContext*, ResourceHandle) noexcept;
		void (*destroyTimeline)(DeviceDeletionContext*, TimelineHandle) noexcept;
		void (*destroyHeap)(DeviceDeletionContext*, HeapHandle) noexcept;
		void (*destroyQueryPool)(DeviceDeletionContext*, QueryPoolHandle) noexcept;
		void (*destroyAccelerationStructure)(DeviceDeletionContext*, AccelerationStructureHandle) noexcept;

		Queue(*getQueue)(Device*, QueueKind) noexcept;
		Result(*createQueue)(Device*, QueueKind, const char* name, Queue&) noexcept;
		void(*destroyQueue)(DeviceDeletionContext*, QueueHandle) noexcept;
		Result(*deviceWaitIdle)(Device*) noexcept;
		void (*flushDeletionQueue)(Device*) noexcept;
		uint32_t(*getDescriptorHandleIncrementSize)(Device*, DescriptorHeapType) noexcept;
		TimestampCalibration(*getTimestampCalibration)(Device*, QueueKind) noexcept;
		CopyableFootprintsInfo(*getCopyableFootprints)(Device*, const FootprintRangeDesc&, CopyableFootprint*, uint32_t) noexcept;
		Result(*getResourceAllocationInfo)(const Device*, const ResourceDesc*, uint32_t, ResourceAllocationInfo*) noexcept;
		Result(*queryFeatureInfo)(const Device*, FeatureInfoHeader*) noexcept;
		Result(*setResidencyPriority)(const Device*, Span<PageableRef>, ResidencyPriority) noexcept; // TODO: I don't think this will map to Vulkan.
		Result(*queryVideoMemoryInfo)(const Device*, uint32_t, MemorySegmentGroup, VideoMemoryInfo&) noexcept;

		// Optional debug name setters (can be nullopt)
		void (*setNameBuffer)(Device*, ResourceHandle, const char*) noexcept;
		void (*setNameTexture)(Device*, ResourceHandle, const char*) noexcept;
		void (*setNameSampler)(Device*, SamplerHandle, const char*) noexcept;
		void (*setNamePipelineLayout)(Device*, PipelineLayoutHandle, const char*) noexcept;
		void (*setNamePipeline)(Device*, PipelineHandle, const char*) noexcept;
		void (*setNameCommandSignature)(Device*, CommandSignatureHandle, const char*) noexcept;
		void (*setNameDescriptorHeap)(Device*, DescriptorHeapHandle, const char*) noexcept;
		void (*setNameTimeline)(Device*, TimelineHandle, const char*) noexcept;
		void (*setNameHeap)(Device*, HeapHandle, const char*) noexcept;
		void (*checkDebugMessages)(Device*) noexcept;
		Result(*getDebugInstrumentationCapabilities)(const Device*, DebugInstrumentationCapabilities&) noexcept;
		Result(*getDebugInstrumentationState)(const Device*, DebugInstrumentationState&) noexcept;
		uint32_t(*getDebugInstrumentationFeatureCount)(const Device*) noexcept;
		Result(*copyDebugInstrumentationFeatures)(const Device*, uint32_t first, DebugInstrumentationFeature*, uint32_t capacity, uint32_t* copied) noexcept;
		uint32_t(*getDebugInstrumentationPipelineCount)(const Device*) noexcept;
		Result(*copyDebugInstrumentationPipelines)(const Device*, uint32_t first, DebugInstrumentationPipeline*, uint32_t capacity, uint32_t* copied) noexcept;
		uint32_t(*getDebugInstrumentationPipelineUsageCount)(const Device*) noexcept;
		Result(*copyDebugInstrumentationPipelineUsages)(const Device*, uint32_t first, DebugInstrumentationPipelineUsage*, uint32_t capacity, uint32_t* copied) noexcept;
		uint32_t(*getDebugInstrumentationDiagnosticCount)(const Device*) noexcept;
		Result(*copyDebugInstrumentationDiagnostics)(const Device*, uint32_t first, DebugInstrumentationDiagnostic*, uint32_t capacity, uint32_t* copied) noexcept;
		uint32_t(*getDebugInstrumentationIssueCount)(const Device*) noexcept;
		Result(*copyDebugInstrumentationIssues)(const Device*, uint32_t first, DebugInstrumentationIssue*, uint32_t capacity, uint32_t* copied) noexcept;
		Result(*setDebugGlobalInstrumentationMask)(Device*, uint64_t) noexcept;
		Result(*setDebugPipelineInstrumentationMask)(Device*, uint64_t pipelineUid, uint64_t featureMask) noexcept;
		Result(*setDebugSynchronousRecording)(Device*, bool) noexcept;
		Result(*setDebugTexelAddressing)(Device*, bool) noexcept;

		// Indirect pipeline sets (abi 12). Unsupported where FeatureInfo IndirectCommands::pipelineSets is false.
		Result(*createIndirectPipelineSet)(Device*, const IndirectPipelineSetDesc&, IndirectPipelineSetPtr&) noexcept;
		// Writes pipelines to [firstIndex, firstIndex + count). An index must not be rewritten while a
		// submitted command list that uses it may still execute; filling unused indices is always allowed.
		Result(*updateIndirectPipelineSet)(Device*, IndirectPipelineSetHandle, uint32_t firstIndex, Span<PipelineHandle>) noexcept;
		void (*destroyIndirectPipelineSet)(DeviceDeletionContext*, IndirectPipelineSetHandle) noexcept;
		void (*setNameIndirectPipelineSet)(Device*, IndirectPipelineSetHandle, const char*) noexcept;

		void (*destroyDevice)(Device*) noexcept;
		uint32_t abi_version = 13;
		Result(*createCompletionWait)(Device*, std::unique_ptr<CompletionWait>&) noexcept = nullptr;
		// A command allocator for exactly this queue's family. A queue CreateQueue hands out need not be of its kind's primary queue's
		// family (an adopted device's spare queue: Vulkan's transfer family beside a graphics-family copy queue), and a command list
		// is submitted only to a queue of the family its allocator was made for.
		Result(*createCommandAllocatorForQueue)(Device*, const Queue&, CommandAllocatorPtr&) noexcept = nullptr;
		// abi_version 14: secondary command lists (CommandList::BeginSecondary). Null where the backend has none.
		Result(*createSecondaryCommandList)(Device*, QueueKind, CommandAllocator, CommandListPtr&) noexcept = nullptr;
		// abi_version 15: the on-disk pipeline cache.
		Result(*openPipelineCache)(Device*, const char* path) noexcept = nullptr;
		Result(*savePipelineCache)(Device*) noexcept = nullptr;
		Result(*getPipelineCacheStats)(const Device*, PipelineCacheStats&) noexcept = nullptr;
		// abi_version 16: format support and the formats a backend stores in another.
		Result(*queryFormatSupport)(const Device*, Format, FormatSupport&) noexcept = nullptr;
		// abi_version 17: a swapchain from a SwapchainDesc.
		Result(*createSwapchainFromDesc)(Device*, const SwapchainDesc&, SwapchainPtr&) noexcept = nullptr;
		// abi_version 18: a buffer view ref pair handed from one buffer to another (a moved buffer keeps its slot).
		Result(*retargetBufferViewRef)(Device*, ResourceHandle from, ResourceHandle to) noexcept = nullptr;
		bool(*hasBufferViewRef)(Device*, ResourceHandle) noexcept = nullptr;
		// abi_version 19: the features the device lacks that nothing can stand in for.
		Result(*missingRequiredFeatures)(const Device*, const DeviceRequirements&, std::vector<std::string>&) noexcept = nullptr;
		// abi_version 20: buffer view ref pairs in slots of the client's heap.
		Result(*setBufferViewRefSlots)(Device*, DescriptorHeapHandle, const BufferViewRefSlotSource&) noexcept = nullptr;
		// abi_version 21: the live ledger's allocations and the live resources, written to files on demand.
		Result(*writeLiveMemoryCsv)(const Device*, const char* path) noexcept = nullptr;
		// abi_version 22: the deferred driver free queue.
		void (*setDeferredFrees)(Device*, bool) noexcept = nullptr;
		void (*setDeferredEpoch)(Device*, uint64_t) noexcept = nullptr;
		DeferredFreeResult (*freeOneDeferred)(Device*, DeferredFreeChooser, void*) noexcept = nullptr;
		uint32_t (*freeAllDeferred)(Device*) noexcept = nullptr;
		DeferredFreeStats (*deferredFrees)(const Device*) noexcept = nullptr;
		// abi_version 23: shader resource views copied into a table's slots.
		Result(*copyShaderResourceViews)(Device*, DescriptorSlot, Span<uint32_t>) noexcept = nullptr;
		// abi_version 24: buffers that are address space until their tiles get memory.
		Result(*createReservedBuffer)(Device*, const ResourceDesc&, ResourcePtr&) noexcept = nullptr;
	};


	struct DeviceDeletionContext {
		void* impl{};
		const DeviceVTable* vt{};
		DeviceDeletionContext() = default;
		DeviceDeletionContext(void* i, const DeviceVTable* v) : impl(i), vt(v) {}
		inline void DestroyQueue(QueueHandle h) noexcept { vt->destroyQueue(this, h); }
		inline void DestroyCommandList(CommandList* cl) noexcept { vt->destroyCommandList(this, cl); }
		inline void DestroySwapchain(Swapchain* sc) noexcept { vt->destroySwapchain(this, sc); }
		inline void DestroyPipelineLayout(PipelineLayoutHandle h) noexcept { vt->destroyPipelineLayout(this, h); }
		inline void DestroyCommandSignature(CommandSignatureHandle h) noexcept { vt->destroyCommandSignature(this, h); }
		inline void DestroyIndirectPipelineSet(IndirectPipelineSetHandle h) noexcept { if (vt->destroyIndirectPipelineSet) vt->destroyIndirectPipelineSet(this, h); }
		inline void DestroyDescriptorHeap(DescriptorHeapHandle h) noexcept { vt->destroyDescriptorHeap(this, h); }
		inline void DestroyCommandAllocator(CommandAllocator* a) noexcept { vt->destroyCommandAllocator(this, a); }
		inline void DestroySampler(SamplerHandle h) noexcept { vt->destroySampler(this, h); }
		inline void DestroyPipeline(PipelineHandle h) noexcept { vt->destroyPipeline(this, h); }
		inline void DestroyWorkGraph(WorkGraphHandle h) noexcept { vt->destroyWorkGraph(this, h); }
		inline void DestroyBuffer(ResourceHandle h) noexcept { vt->destroyBuffer(this, h); }
		inline void DestroyTexture(ResourceHandle h) noexcept { vt->destroyTexture(this, h); }
		inline void DestroyTimeline(TimelineHandle t) noexcept { vt->destroyTimeline(this, t); }
		inline void DestroyHeap(HeapHandle h) noexcept { vt->destroyHeap(this, h); }
		inline void DestroyQueryPool(QueryPoolHandle h) noexcept { vt->destroyQueryPool(this, h); }
		inline void DestroyAccelerationStructure(AccelerationStructureHandle h) noexcept { vt->destroyAccelerationStructure(this, h); }
	};

	struct CommandAllocatorVTable {
		void (*reset)(CommandAllocator*) noexcept;  // allocator Reset()
		uint32_t abi_version = 1;
		// ABI 2.
		void (*trim)(CommandAllocator*) noexcept = nullptr;
		bool sharedLists = false;  // see CommandAllocator::SupportsSharedLists
	};

	class CommandAllocator {
	public:
		CommandAllocator() = default;
		explicit CommandAllocator(CommandAllocatorHandle handle) : handle(handle) {}
		void* impl{}; // backend wrap (owns Handle32)
		// Optional stable backend record cached by the owning backend.
		void* backendState{};
		const CommandAllocatorVTable* vt{}; // vtable
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_CA_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; backendState = nullptr; vt = nullptr; } // Naming conflict with vt->reset
		inline void Recycle() noexcept { vt->reset(this); } // GPU-side reset (allocator->Reset)
		/**
		 * @brief Gives memory that the allocator's lists no longer use back to the system. Call it after lists of the
		 * allocator were reset or freed. Nothing may record, reset or free a list of the allocator at the same time.
		 * Vulkan: vkTrimCommandPool. D3D12: does nothing.
		 */
		inline void Trim() noexcept { if (vt && vt->abi_version >= 2 && vt->trim) vt->trim(this); }
		/**
		 * @brief True when one list of the allocator can be reset without resetting the others (CommandList::Recycle with
		 * this allocator), so many lists can share it. Only one of them may record at a time. Vulkan: true. D3D12: false,
		 * because a list's reset only adds to its allocator's memory, and only the allocator's own reset frees it.
		 */
		bool SupportsSharedLists() const noexcept { return vt && vt->abi_version >= 2 && vt->sharedLists; }
		const CommandAllocatorHandle& GetHandle() const noexcept { return handle; }

	private:
		CommandAllocatorHandle handle;
	};

	class Device {
	public:
		DeviceDeletionContext deletionContext;
		void* impl{};
		const DeviceVTable* vt{};
		Device() = default;
		Device(void* i, const DeviceVTable* v) : deletionContext(i, v), impl(i), vt(v) {}
		explicit constexpr operator bool() const noexcept {
			return impl != nullptr && vt != nullptr && vt->abi_version >= RHI_DEVICE_ABI_MIN;
		}
		constexpr bool IsValid() const noexcept { return static_cast<bool>(*this); }
		constexpr void Reset() noexcept { impl = nullptr; vt = nullptr; }
		Result CreatePipeline(const PipelineStreamItem* items, uint32_t count, PipelinePtr& out) noexcept;
		Result CreateWorkGraph(const WorkGraphDesc& d, WorkGraphPtr& out) noexcept {
			return vt->createWorkGraph ? vt->createWorkGraph(this, d, out) : Result::Unsupported;
		}
		Result CreateCommandList(QueueKind q, CommandAllocator alloc, CommandListPtr& out) noexcept { return vt->createCommandList(this, q, alloc, out); }
		/**
		 * @brief A secondary command list, recorded from `alloc` and executed inside another list's pass (CommandList::
		 * ExecuteCommands), never submitted. It is not recording when created: Recycle(alloc), then BeginSecondary. Recording
		 * is externally synchronized per allocator, so give each recording thread its own allocator. D3D12: a bundle, from a
		 * bundle allocator kept beside `alloc` (whose Recycle resets both).
		 */
		Result CreateSecondaryCommandList(QueueKind q, CommandAllocator alloc, CommandListPtr& out) noexcept {
			return vt->abi_version >= 14 && vt->createSecondaryCommandList ? vt->createSecondaryCommandList(this, q, alloc, out) : Result::Unsupported;
		}
		void DestroyCommandList(CommandList* cl) noexcept { deletionContext.DestroyCommandList(cl); }
		Queue GetQueue(QueueKind q) noexcept { return vt->getQueue(this, q); }
		Result CreateQueue(QueueKind k, const char* name, Queue& out) noexcept { return vt->createQueue(this, k, name, out); }
		void DestroyQueue(QueueHandle h) noexcept { deletionContext.DestroyQueue(h); }
		Result WaitIdle() noexcept { return vt->deviceWaitIdle(this); }
		Result CreateCompletionWait(std::unique_ptr<CompletionWait>& out) noexcept {
			return vt->abi_version >= 13 && vt->createCompletionWait ? vt->createCompletionWait(this, out) : Result::Unsupported;
		}
		void FlushDeletionQueue() noexcept { vt->flushDeletionQueue(this); }
		Result CreateSwapchain(void* hwnd, const uint32_t w, const uint32_t h, const Format fmt, const uint32_t buffers, const bool allowTearing, SwapchainPtr& out) noexcept { return vt->createSwapchain(this, hwnd, w, h, fmt, buffers, allowTearing, out); }
		/// Creates a swapchain from a desc (SwapchainDesc: the colour space, a presentation layer). A backend without it
		/// takes only an SDR desc without a presentation layer, through the older overload.
		/// Vulkan: PresentOccluded, with no swapchain in out, while the window has no client area (minimized). Failed() does not
		/// count it as a failure, so check out too. Ask again once the window has one.
		Result CreateSwapchain(const SwapchainDesc& desc, SwapchainPtr& out) noexcept {
			if (vt->abi_version >= 17 && vt->createSwapchainFromDesc) return vt->createSwapchainFromDesc(this, desc, out);
			if (desc.presentationLayer || desc.colorSpace != SwapchainColorSpace::SrgbNonlinear) return Result::Unsupported;
			return vt->createSwapchain(this, desc.hwnd, desc.width, desc.height, desc.format, desc.bufferCount, desc.allowTearing, out);
		}
		void DestroySwapchain(Swapchain* sc) noexcept { deletionContext.DestroySwapchain(sc); }
		Result CreatePipelineLayout(const PipelineLayoutDesc& d, PipelineLayoutPtr& out) noexcept { return vt->createPipelineLayout(this, d, out); }
		void DestroyPipelineLayout(PipelineLayoutHandle h) noexcept { deletionContext.DestroyPipelineLayout(h); }
		Result CreateCommandSignature(const CommandSignatureDesc& d, const PipelineLayoutHandle layout, CommandSignaturePtr& out) noexcept;
		void DestroyCommandSignature(CommandSignatureHandle h) noexcept { deletionContext.DestroyCommandSignature(h); }
		Result CreateIndirectPipelineSet(const IndirectPipelineSetDesc& d, IndirectPipelineSetPtr& out) noexcept {
			return vt->createIndirectPipelineSet ? vt->createIndirectPipelineSet(this, d, out) : Result::Unsupported;
		}
		Result UpdateIndirectPipelineSet(IndirectPipelineSetHandle h, uint32_t firstIndex, Span<PipelineHandle> pipelines) noexcept {
			return vt->updateIndirectPipelineSet ? vt->updateIndirectPipelineSet(this, h, firstIndex, pipelines) : Result::Unsupported;
		}
		void DestroyIndirectPipelineSet(IndirectPipelineSetHandle h) noexcept { deletionContext.DestroyIndirectPipelineSet(h); }
		Result CreateDescriptorHeap(const DescriptorHeapDesc& d, DescriptorHeapPtr& out) noexcept { return vt->createDescriptorHeap(this, d, out); }
		void DestroyDescriptorHeap(DescriptorHeapHandle h) noexcept { deletionContext.DestroyDescriptorHeap(h); }
		Result CreateConstantBufferView(DescriptorSlot s, const ResourceHandle& b, const CbvDesc& d) noexcept { 
			notes::NoteView(s, b, d);
			return vt->createConstantBufferView(this, s, b, d);
		}
		// An invalid resource writes a null view (reads return zero; textures need a format). Vulkan needs
		// VK_EXT_robustness2 nullDescriptor and returns Unsupported without it.
		Result CreateShaderResourceView(DescriptorSlot s, const ResourceHandle& resource, const SrvDesc& d) noexcept { 
			notes::NoteView(s, resource, d);
			return vt->createShaderResourceView(this, s, resource, d);
		}
		// Copies the shader resource views last created (CreateShaderResourceView) in these slots of first's heap into first and
		// the slots after it, one for each source. For a table a layout binds (LayoutBindingRange::shaderResources). No submission
		// that may still run may use the destination slots. D3D12 only, on a shader-visible heap: elsewhere Unsupported.
		// InvalidArgument, with nothing copied, when a source slot never held such a view.
		Result CopyShaderResourceViews(DescriptorSlot first, Span<uint32_t> sources) noexcept {
			return vt->abi_version >= 23 && vt->copyShaderResourceViews ? vt->copyShaderResourceViews(this, first, sources) : Result::Unsupported;
		}
		Result CreateUnorderedAccessView(DescriptorSlot s, const ResourceHandle& resource, const UavDesc& d) noexcept { 
			notes::NoteView(s, resource, d);
			return vt->createUnorderedAccessView(this, s, resource, d);
		}
		Result CreateSampler(DescriptorSlot s, const SamplerDesc& d) noexcept {
			notes::NoteSampler(s);
			return vt->createSampler(this, s, d);
		}
		Result CreateRenderTargetView(DescriptorSlot s, const ResourceHandle& resource, const RtvDesc& d) noexcept { 
			notes::NoteView(s, resource, d);
			return vt->createRenderTargetView(this, s, resource, d);
		}
		Result CreateDepthStencilView(DescriptorSlot s, const ResourceHandle& resource, const DsvDesc& d) noexcept { 
			notes::NoteView(s, resource, d);
			return vt->createDepthStencilView(this, s, resource, d);
		}
		Result CreateCommandAllocator(const QueueKind q, CommandAllocatorPtr& out) noexcept { return vt->createCommandAllocator(this, q, out); }
		/** @brief A command allocator for the lists submitted to this queue (its family, which its kind's primary queue may not share). */
		Result CreateCommandAllocator(const Queue& q, CommandAllocatorPtr& out) noexcept {
			return vt->createCommandAllocatorForQueue ? vt->createCommandAllocatorForQueue(this, q, out) : vt->createCommandAllocator(this, q.GetKind(), out);
		}
		void DestroyCommandAllocator(CommandAllocator* a) noexcept { deletionContext.DestroyCommandAllocator(a); }
		Result CreateCommittedResource(const ResourceDesc& d, ResourcePtr& out) noexcept;
		void DestroySampler(SamplerHandle h) noexcept { deletionContext.DestroySampler(h); }
		void DestroyPipeline(PipelineHandle h) noexcept { deletionContext.DestroyPipeline(h); }
		void DestroyWorkGraph(WorkGraphHandle h) noexcept { deletionContext.DestroyWorkGraph(h); }
		void DestroyBuffer(ResourceHandle h) noexcept { deletionContext.DestroyBuffer(h); }
		void DestroyTexture(ResourceHandle h) noexcept { deletionContext.DestroyTexture(h); }
		uint32_t GetDescriptorHandleIncrementSize(DescriptorHeapType t) noexcept { return vt->getDescriptorHandleIncrementSize(this, t); }
		Result CreateTimeline(TimelinePtr& out, uint64_t initial = 0, const char* name = nullptr, bool shared = false) noexcept;
		void DestroyTimeline(TimelineHandle t) noexcept { deletionContext.DestroyTimeline(t); }
		Result CreateHeap(const HeapDesc& h, HeapPtr& out) const noexcept { return vt->createHeap(this, h, out); }
		void DestroyHeap(HeapHandle h) noexcept { deletionContext.DestroyHeap(h); }
		Result CreatePlacedResource(const HeapHandle heap, const uint64_t offset, const ResourceDesc& rd, ResourcePtr& out) noexcept;
		// A device-local buffer that is address space only. Queue::UpdateBufferTiles gives its 64 KiB tiles memory and takes it away.
		// Unsupported where ResourceAllocationFeatureInfo::reservedBuffers is false.
		Result CreateReservedBuffer(const ResourceDesc& rd, ResourcePtr& out) noexcept;
		Result CreateQueryPool(const QueryPoolDesc& d, QueryPoolPtr& out) noexcept { return vt->createQueryPool(this, d, out); }
		void DestroyQueryPool(QueryPoolHandle h) noexcept { deletionContext.DestroyQueryPool(h); }
		Result GetAccelerationStructurePrebuildInfo(const AccelerationStructureBuildInputs& inputs, AccelerationStructurePrebuildInfo& out) noexcept { return vt->getAccelerationStructurePrebuildInfo(this, inputs, &out); }
		Result CreateAccelerationStructure(const AccelerationStructureDesc& d, AccelerationStructurePtr& out) noexcept;
		void DestroyAccelerationStructure(AccelerationStructureHandle h) noexcept { deletionContext.DestroyAccelerationStructure(h); }
		uint64_t GetAccelerationStructureDeviceAddress(AccelerationStructureHandle h) noexcept { return vt->getAccelerationStructureDeviceAddress(this, h); }
		uint64_t GetBufferDeviceAddress(GpuBufferAddress address) noexcept { return vt->getBufferDeviceAddress ? vt->getBufferDeviceAddress(this, address) : 0; }
		// The buffer's view ref at address.offset (rhi_shader_abi.h): its raw view pair, made on the first ask and freed with the
		// buffer. {0, 0} when the buffer has none (no heap set with SetBufferViewRefSlots, the heap full, a readback buffer, an offset
		// past 4 GiB).
		BufferViewRef GetBufferViewRef(GpuBufferAddress address) noexcept { return vt->getBufferViewRef ? vt->getBufferViewRef(this, address) : BufferViewRef{}; }
		/**
		 * @brief Gives `from`'s buffer view ref pair to `to`, for a buffer moved to new memory.
		 *
		 * The slot stays the same, so refs already handed out keep working. The pair's descriptors are written again for `to`
		 * wherever they live. Afterwards `from` has no pair, and destroying it frees none.
		 *
		 * The caller guarantees that no GPU work reads the slot while this runs (an idle GPU): the descriptors change in place.
		 *
		 * @return Ok when the pair moved or `from` had none (nothing to do). InvalidArgument when `to` is not a live buffer, has
		 * no device address (Vulkan), or already has a pair. Unsupported when the backend has no view refs.
		 */
		Result RetargetBufferViewRef(ResourceHandle from, ResourceHandle to) noexcept {
			return vt->abi_version >= 18 && vt->retargetBufferViewRef ? vt->retargetBufferViewRef(this, from, to) : Result::Unsupported;
		}
		/**
		 * @brief Sets the heap buffer view ref pairs go in, and the allocator their slots come from.
		 *
		 * The heap is the client's shader-visible CBV/SRV/UAV heap, the one shaders index refs in. Until it is set, GetBufferViewRef
		 * returns {0, 0}. Setting it again, or clearing it with an invalid handle, drops every pair without giving its slots back:
		 * refs already handed out then read whatever the old slots hold. Destroying the heap clears it the same way.
		 * `source` must stay valid until the heap is cleared or destroyed.
		 *
		 * @return Ok. InvalidArgument for a heap that is not a shader-visible resource heap or a source without both functions.
		 * Unsupported when the backend has no view refs.
		 */
		Result SetBufferViewRefSlots(DescriptorHeapHandle heap, const BufferViewRefSlotSource& source) noexcept {
			return vt->abi_version >= 20 && vt->setBufferViewRefSlots ? vt->setBufferViewRefSlots(this, heap, source) : Result::Unsupported;
		}
		/** @brief True when the buffer has a view ref pair (GetBufferViewRef made one and it was not retargeted away). */
		bool HasBufferViewRef(ResourceHandle buffer) noexcept {
			return vt->abi_version >= 18 && vt->hasBufferViewRef ? vt->hasBufferViewRef(this, buffer) : false;
		}
		Result GetRayTracingShaderGroupHandles(PipelineHandle p, uint32_t firstGroup, uint32_t groupCount, void* outData, uint32_t outDataBytes) noexcept { return vt->getRayTracingShaderGroupHandles(this, p, firstGroup, groupCount, outData, outDataBytes); }
		Result SetRayTracingPipelineStackSize(PipelineHandle p, uint64_t stackSizeBytes) noexcept { return vt->setRayTracingPipelineStackSize(this, p, stackSizeBytes); }
		Result GetRayTracingAccelerationStructureOperationPrebuildInfo(const RayTracingRtasOperationInputs& inputs, RayTracingRtasPrebuildInfo& out) noexcept { return vt->getRayTracingAccelerationStructureOperationPrebuildInfo ? vt->getRayTracingAccelerationStructureOperationPrebuildInfo(this, inputs, &out) : Result::Unsupported; }
		// Result size (destination, 128-byte aligned) and scratch for an OMM array build. updateScratchDataSizeInBytes is 0.
		Result GetOpacityMicromapArrayPrebuildInfo(const RayTracingOpacityMicromapArrayInputs& inputs, AccelerationStructurePrebuildInfo& out) noexcept { return vt->getOpacityMicromapArrayPrebuildInfo ? vt->getOpacityMicromapArrayPrebuildInfo(this, inputs, &out) : Result::Unsupported; }
		TimestampCalibration GetTimestampCalibration(QueueKind q) noexcept { return vt->getTimestampCalibration(this, q); }
		CopyableFootprintsInfo GetCopyableFootprints(const FootprintRangeDesc& r, CopyableFootprint* out, uint32_t outCap) noexcept {
			return vt->getCopyableFootprints(this, r, out, outCap);
		}
		/** @brief The memory each resource takes. A block-compressed texture written through an uncompressed view needs its
		 * castableFormats in the description. On failure every size is UINT64_MAX: plan nothing with it. */
		Result GetResourceAllocationInfo(const ResourceDesc* resourceDescriptions, uint32_t numResourceDescriptions, ResourceAllocationInfo* outAllocationInfo) const noexcept {
			return vt->getResourceAllocationInfo(this, resourceDescriptions, numResourceDescriptions, outAllocationInfo);
		}
		Result QueryFeatureInfo(FeatureInfoHeader* chain) const noexcept { return vt->queryFeatureInfo(this, chain); }
		// What command recording holds now (CommandMemoryFeatureInfo): lists, allocators and their scratch pages. Zero where
		// the backend does not count it.
		CommandMemoryFeatureInfo CommandMemoryStats() const noexcept {
			CommandMemoryFeatureInfo info{};
			(void)QueryFeatureInfo(&info.header);
			return info;
		}
		// The device memory the backend has allocated and not freed, by site and kind (LiveMemoryFeatureInfo). `counted` is false
		// where the backend does not keep the ledger.
		LiveMemoryFeatureInfo LiveMemoryStats() const noexcept {
			LiveMemoryFeatureInfo info{};
			(void)QueryFeatureInfo(&info.header);
			return info;
		}
		// The driver objects the backend has alive and the driver's own memory by object type (DriverObjectsFeatureInfo).
		// `counted` is false where the backend does not count them.
		DriverObjectsFeatureInfo DriverObjectStats() const noexcept {
			DriverObjectsFeatureInfo info{};
			(void)QueryFeatureInfo(&info.header);
			return info;
		}
		/**
		 * @brief Writes every allocation of the live ledger to `path` (CSV: bytes, site, kind, name, largest first) and every live
		 * resource with its memory to `path` + ".resources.csv". Unsupported where the backend has neither (abi_version 21).
		 */
		Result WriteLiveMemoryCsv(const char* path) const noexcept {
			return vt->abi_version >= 21 && vt->writeLiveMemoryCsv ? vt->writeLiveMemoryCsv(this, path) : Result::Unsupported;
		}
		/**
		 * @brief Turns the deferred free queue on or off. Off (the default): driver memory frees (Vulkan vkFreeMemory, D3D12 the
		 * last release of a heap or committed resource) run where the memory is released. On: they wait in a queue until
		 * FreeOneDeferred or FreeAllDeferred runs them, so the caller decides which thread pays for them and when. Everything
		 * else about a destroy (the handle, views, the buffer or image object) still happens at once. Turning it off frees
		 * everything queued. A failed driver allocation frees the queue and tries once more. The device frees it at destroy.
		 */
		void SetDeferredFrees(bool on) noexcept {
			if (vt->abi_version >= 22 && vt->setDeferredFrees) vt->setDeferredFrees(this, on);
		}
		/** @brief The value stamped on frees queued from now on (DeferredFreeEntryView::epoch), such as a present count. */
		void SetDeferredEpoch(uint64_t epoch) noexcept {
			if (vt->abi_version >= 22 && vt->setDeferredEpoch) vt->setDeferredEpoch(this, epoch);
		}
		/**
		 * @brief Frees the queued entry `chooser` picks, outside the queue's lock. Returns its bytes and the driver call's time,
		 * or zero bytes when the chooser stopped or the queue is empty. Any thread; frees from several threads run in parallel.
		 */
		DeferredFreeResult FreeOneDeferred(DeferredFreeChooser chooser, void* ctx) noexcept {
			return vt->abi_version >= 22 && vt->freeOneDeferred ? vt->freeOneDeferred(this, chooser, ctx) : DeferredFreeResult{};
		}
		/** @brief Frees everything queued now. Returns how many entries it freed. */
		uint32_t FreeAllDeferred() noexcept {
			return vt->abi_version >= 22 && vt->freeAllDeferred ? vt->freeAllDeferred(this) : 0u;
		}
		/** @brief The queue's size and counters. Atomics only: cheap from any thread. */
		DeferredFreeStats DeferredFrees() const noexcept {
			return vt->abi_version >= 22 && vt->deferredFrees ? vt->deferredFrees(this) : DeferredFreeStats{};
		}
		Result SetResidencyPriority(const Span<PageableRef>& resources, ResidencyPriority p) const noexcept { return vt->setResidencyPriority(this, resources, p); }
		Result QueryVideoMemoryInfo(uint32_t nodeIndex, MemorySegmentGroup segmentGroup, VideoMemoryInfo& out) const noexcept {
			return vt->queryVideoMemoryInfo(this, nodeIndex, segmentGroup, out);
		}
		/**
		 * @brief Opens the on-disk pipeline cache at `path` (null closes it), replacing any open one without saving it.
		 * Every pipeline created afterwards goes through it. A file for another device or driver, or a damaged one, is
		 * ignored and replaced on the next save. DeviceCreateInfo::pipelineCachePath opens one at creation; an adopted
		 * device opens it here. Other threads may create pipelines meanwhile: this waits for the ones in the driver, and new ones wait for
		 * it, so call it where neither matters. Vulkan keeps one set of files per device configuration (its enabled extensions and
		 * features): `path` gets `.dev<hash>` before its extension, so DXVK's device and BasicRHI's own never load each other's pipelines.
		 * Opening deletes the sets no device used for long (rhi_pipeline_cache_files.h, which can also count and remove them all).
		 */
		Result OpenPipelineCache(const char* path) noexcept {
			return vt->abi_version >= 15 && vt->openPipelineCache ? vt->openPipelineCache(this, path) : Result::Unsupported;
		}
		/**
		 * @brief Writes the pipeline cache to its file (a temporary file, then a rename). Safe while other threads create
		 * pipelines. Does nothing when no pipeline was added since the last load or save. Destroying the device saves too.
		 */
		Result SavePipelineCache() noexcept {
			return vt->abi_version >= 15 && vt->savePipelineCache ? vt->savePipelineCache(this) : Result::Unsupported;
		}
		/** @brief The pipeline cache's load result and hit, miss and save counters. */
		Result GetPipelineCacheStats(PipelineCacheStats& out) const noexcept {
			out = {};
			return vt->abi_version >= 15 && vt->getPipelineCacheStats ? vt->getPipelineCacheStats(this, out) : Result::Unsupported;
		}
		/**
		 * @brief How the device stores and reads `format` (FormatSupport). Unsupported (out cleared) on an older backend; Ok with
		 * usage FU_None for a format the device cannot use at all. Any thread.
		 */
		Result QueryFormatSupport(Format format, FormatSupport& out) const noexcept {
			out = {};
			return vt->abi_version >= 16 && vt->queryFormatSupport ? vt->queryFormatSupport(this, format, out) : Result::Unsupported;
		}
		/**
		 * @brief Every feature the device lacks that BasicRHI, or the host's a_requirements, has no other path for, one readable entry
		 * each (such as "Vulkan 1.3 (the driver reports 1.2)"). Each check is logged. Call once, after the device is created or
		 * adopted and before any work. Unsupported (out empty) on an older backend.
		 */
		Result MissingRequiredFeatures(const DeviceRequirements& a_requirements, std::vector<std::string>& out) const noexcept {
			out.clear();
			return vt->abi_version >= 19 && vt->missingRequiredFeatures ? vt->missingRequiredFeatures(this, a_requirements, out) : Result::Unsupported;
		}
		void CheckDebugMessages() noexcept { if (vt->checkDebugMessages) vt->checkDebugMessages(this); }
		void Destroy() noexcept { vt->destroyDevice(this); impl = nullptr; vt = nullptr; }
	};

	// ObjectPtr defined here so Device is a complete type.
	template<class TObject>
	class ObjectPtr {
	public:
		using DestroyFn = void(*)(Device&, TObject&) noexcept;

		ObjectPtr() = default;

		ObjectPtr(Device dev, TObject obj, DestroyFn dfn, std::shared_ptr<void> keepAlive = {}) noexcept
			: dev_(dev)
			, obj_(obj)
			, destroy_(dfn)
			, keepAlive_(std::move(keepAlive))
		{
		}

		~ObjectPtr() noexcept { Reset(); }

		ObjectPtr(const ObjectPtr&) = delete;
		ObjectPtr& operator=(const ObjectPtr&) = delete;

		ObjectPtr(ObjectPtr&& o) noexcept { *this = std::move(o); }
		ObjectPtr& operator=(ObjectPtr&& o) noexcept {
			if (this == &o) return *this;
			Reset();
			dev_ = o.dev_;
			obj_ = o.obj_;
			destroy_ = o.destroy_;
			keepAlive_ = std::move(o.keepAlive_);
			o.destroy_ = nullptr;
			o.obj_ = {};
			o.dev_ = {};
			return *this;
		}

		TObject* operator->() noexcept { return &obj_; }
		const TObject* operator->() const noexcept { return &obj_; }
		explicit operator bool() const noexcept { return static_cast<bool>(obj_); }
		TObject& Get() noexcept { return obj_; }
		const TObject& Get() const noexcept { return obj_; }

		void Reset() noexcept {
			if (!destroy_) {
				obj_ = {};
				dev_ = {};
				keepAlive_.reset();
				return;
			}

			// Keep backend alive while running the destroy callback.
			auto keepAlive = std::move(keepAlive_);
			auto dfn = destroy_;

			// Copy out raw handles in case dfn() indirectly touches *this*.
			Device dev = dev_;
			TObject obj = obj_;

			// Poison first so double-Reset is safe.
			destroy_ = nullptr;
			obj_ = {};
			dev_ = {};
			keepAlive_.reset();

			if (dfn && static_cast<bool>(obj)) {
				dfn(dev, obj);
			}
			// keepAlive drops here
		}

		TObject Release() noexcept {
			destroy_ = nullptr;
			keepAlive_.reset();
			dev_ = {};
			return std::exchange(obj_, {});
		}

		const std::shared_ptr<void>& KeepAliveRef() const noexcept { return keepAlive_; }
		std::shared_ptr<void> KeepAlive() const noexcept { return keepAlive_; }

	private:
		Device    dev_{};
		TObject   obj_{};
		DestroyFn destroy_{};
		std::shared_ptr<void> keepAlive_{};
	};

	class DevicePtr : public ObjectPtr<Device> {
	public:
		using DestroyFn = ObjectPtr<Device>::DestroyFn;
		DevicePtr() = default;

		explicit DevicePtr(Device d, DestroyFn fn, std::shared_ptr<void> keepAlive) noexcept
			: ObjectPtr<Device>(d, d, fn, std::move(keepAlive)) {}

		using ObjectPtr<Device>::KeepAlive;
		using ObjectPtr<Device>::KeepAliveRef;
	};


}

#include "rhi_notes.h"
#include "rhi_object_notes.h"

namespace rhi {
	inline Result Device::CreatePipeline(const PipelineStreamItem* items, uint32_t count, PipelinePtr& out) noexcept {
		const Result result = vt->createPipelineFromStream(this, items, count, out);
		if (result == Result::Ok && out) notes::NotePipeline(out->GetHandle(), items, count);
		return result;
	}
	inline Result Device::CreateCommittedResource(const ResourceDesc& d, ResourcePtr& out) noexcept {
		const Result result = vt->createCommittedResource(this, d, out);
		if (result == Result::Ok && out) notes::NoteResource(out->GetHandle(), d);
		return result;
	}
	inline Result Device::CreatePlacedResource(const HeapHandle heap, const uint64_t offset, const ResourceDesc& rd, ResourcePtr& out) noexcept {
		const Result result = vt->createPlacedResource(this, heap, offset, rd, out);
		if (result == Result::Ok && out) notes::NoteResource(out->GetHandle(), rd, heap, offset);
		return result;
	}
	inline Result Device::CreateReservedBuffer(const ResourceDesc& rd, ResourcePtr& out) noexcept {
		if (vt->abi_version < 24 || !vt->createReservedBuffer) return Result::Unsupported;
		const Result result = vt->createReservedBuffer(this, rd, out);
		if (result == Result::Ok && out) notes::NoteResource(out->GetHandle(), rd);
		return result;
	}
	inline Result Device::CreateCommandSignature(const CommandSignatureDesc& d, const PipelineLayoutHandle layout, CommandSignaturePtr& out) noexcept {
		const Result result = vt->createCommandSignature(this, d, layout, out);
		if (result == Result::Ok && out) notes::NoteSignature(out->GetHandle(), d);
		return result;
	}
	inline Result Device::CreateAccelerationStructure(const AccelerationStructureDesc& d, AccelerationStructurePtr& out) noexcept {
		const Result result = vt->createAccelerationStructure(this, d, out);
		if (result == Result::Ok && out) notes::NoteAccelerationStructure(out->GetHandle(), d);
		return result;
	}
	inline Result Device::CreateTimeline(TimelinePtr& out, uint64_t initial, const char* name, bool shared) noexcept {
		const Result result = vt->createTimeline(this, initial, name, shared, out);
		if (result == Result::Ok && out) notes::NoteTimeline(out->GetHandle(), name);
		return result;
	}

	inline Result Queue::Submit(Span<CommandList> lists, const SubmitDesc& s) noexcept {
		if (auto* sink = notes::Submissions().load(std::memory_order_acquire)) sink->Submit(*this, lists, s);
		const notes::SubmitScope submitting;
		return vt->submit(this, lists, s);
	}
	inline Result Queue::Signal(const TimelinePoint& p) noexcept {
		if (auto* sink = notes::Submissions().load(std::memory_order_acquire)) sink->Signal(*this, p);
		return vt->signal(this, p);
	}
	inline Result Queue::Wait(const TimelinePoint& p) noexcept {
		if (auto* sink = notes::Submissions().load(std::memory_order_acquire)) sink->Wait(*this, p);
		return vt->wait(this, p);
	}
	inline void Queue::CheckDebugMessages() noexcept { if (vt->checkDebugMessages) vt->checkDebugMessages(this); }

	inline uint32_t Swapchain::ImageCount() noexcept { return vt->imageCount(this); }
	inline uint32_t Swapchain::CurrentImageIndex() noexcept { return vt->currentImageIndex(this); }
	//inline ViewHandle Swapchain::RTV(uint32_t i) noexcept { return vt->rtv(this, i); }
	inline ResourceHandle Swapchain::Image(uint32_t i) noexcept { return vt->image(this, i); }
	inline Result Swapchain::Present(bool vsync) noexcept {
		if (auto* sink = notes::Submissions().load(std::memory_order_acquire)) sink->Present(*this, nullptr);
		return vt->present(this, vsync, nullptr);
	}
	inline Result Swapchain::Present(bool vsync, const PresentSyncDesc& sync) noexcept {
		if (auto* sink = notes::Submissions().load(std::memory_order_acquire)) sink->Present(*this, &sync);
		return vt->present(this, vsync, &sync);
	}

	inline void CommandList::End() noexcept {
		if (auto* lists = notes::Lists().load(std::memory_order_acquire)) lists->Ended(*this);
		vt->end(this);
	}
	inline Result CommandList::EndChecked() noexcept {
		if (!SupportsCheckedEnd()) return Result::Unsupported;
		if (auto* lists = notes::Lists().load(std::memory_order_acquire)) lists->Ended(*this);
		return vt->endChecked(this);
	}
	inline void CommandList::ClearRenderTargetView(DescriptorSlot s, const ClearValue& c) noexcept {
		if (auto* sink = notes::For(*this)) sink->ClearRenderTarget(s, c);
		vt->clearRenderTargetViewBySlot(this, s, c);
	}
	inline void CommandList::ClearDepthStencilView(DescriptorSlot s, bool clearDepth, bool clearStencil, float depth, uint8_t stencil) noexcept {
		if (auto* sink = notes::For(*this)) sink->ClearDepthStencil(s, clearDepth, clearStencil, depth, stencil);
		vt->clearDepthStencilViewBySlot(this, s, clearDepth, clearStencil, depth, stencil);
	}
	inline void CommandList::ExecuteCommands(Span<CommandList* const> lists) noexcept {
		if (!SupportsSecondaryLists()) return;
		if (auto* sink = notes::For(*this)) sink->ExecuteLists(lists);
		vt->executeCommands(this, lists);
	}
	inline void CommandList::SetStencilRef(uint32_t reference) noexcept {
		if (!IsValid() || vt->abi_version < 9 || !vt->setStencilRef) return;
		if (auto* sink = notes::For(*this)) sink->StencilRef(reference);
		vt->setStencilRef(this, reference);
	}
	inline void CommandList::SetBlendFactor(const float rgba[4]) noexcept {
		if (!IsValid() || vt->abi_version < 9 || !vt->setBlendFactor || !rgba) return;
		if (auto* sink = notes::For(*this)) sink->BlendFactor(rgba);
		vt->setBlendFactor(this, rgba);
	}
	inline void CommandList::SetViewports(Span<const Viewport> viewports) noexcept {
		if (!IsValid() || vt->abi_version < 9 || !vt->setViewports || viewports.size == 0) return;
		if (auto* sink = notes::For(*this)) sink->Viewports(viewports);
		vt->setViewports(this, viewports);
	}
	inline void CommandList::SetScissors(Span<const ScissorRect> scissors) noexcept {
		if (!IsValid() || vt->abi_version < 9 || !vt->setScissors || scissors.size == 0) return;
		if (auto* sink = notes::For(*this)) sink->Scissors(scissors);
		vt->setScissors(this, scissors);
	}
	inline void CommandList::Recycle(const CommandAllocator& alloc) noexcept {
		if (auto* lists = notes::Lists().load(std::memory_order_acquire)) lists->Begun(*this);
		vt->recycle(this, alloc);
	}
	inline void CommandList::BeginPass(const PassBeginInfo& p) noexcept {
		if (auto* sink = notes::For(*this)) sink->Pass(p);
		vt->beginPass(this, p);
	}
	inline void CommandList::EndPass() noexcept {
		if (auto* sink = notes::For(*this)) sink->EndPass();
		vt->endPass(this);
	}
	inline void CommandList::Barriers(const BarrierBatch& b) noexcept {
		if (auto* sink = notes::For(*this)) sink->Barriers(b);
		vt->barriers(this, b);
	}
	inline void CommandList::BindLayout(PipelineLayoutHandle l) noexcept {
		if (auto* sink = notes::For(*this)) sink->Layout(l);
		vt->bindLayout(this, l);
	}
	inline void CommandList::BindPipeline(PipelineHandle p) noexcept {
		if (auto* sink = notes::For(*this)) sink->Pipeline(p);
		vt->bindPipeline(this, p);
	}
	inline void CommandList::SetVertexBuffers(uint32_t startSlot, uint32_t numViews, VertexBufferView* pBufferViews) noexcept {
		if (auto* sink = notes::For(*this)) sink->VertexBuffers(startSlot, { pBufferViews, numViews });
		vt->setVertexBuffers(this, startSlot, numViews, pBufferViews);
	}
	inline void CommandList::SetIndexBuffer(const IndexBufferView& v) noexcept {
		if (auto* sink = notes::For(*this)) sink->IndexBuffer(v);
		vt->setIndexBuffer(this, v);
	}
	inline void CommandList::Draw(uint32_t v, uint32_t i, uint32_t fv, uint32_t fi) noexcept {
		if (auto* sink = notes::For(*this)) sink->Draw(v, i, fv, fi);
		vt->draw(this, v, i, fv, fi);
	}
	inline void CommandList::DrawIndexed(uint32_t i, uint32_t inst, uint32_t firstIdx, int32_t vOff, uint32_t firstI) noexcept {
		if (auto* sink = notes::For(*this)) sink->DrawIndexed(i, inst, firstIdx, vOff, firstI);
		vt->drawIndexed(this, i, inst, firstIdx, vOff, firstI);
	}
	inline void CommandList::Dispatch(uint32_t x, uint32_t y, uint32_t z) noexcept {
		if (auto* sink = notes::For(*this)) sink->Dispatch(x, y, z);
		vt->dispatch(this, x, y, z);
	}
	inline void CommandList::BuildAccelerationStructures(const AccelerationStructureBuildDesc* descs, uint32_t count) noexcept {
		if (auto* sink = notes::For(*this)) sink->BuildAccelerationStructures({ descs, count });
		vt->buildAccelerationStructures(this, descs, count);
	}
	inline void CommandList::CopyAccelerationStructure(const AccelerationStructureCopyDesc& desc) noexcept {
		if (auto* sink = notes::For(*this)) sink->CopyAccelerationStructure(desc);
		vt->copyAccelerationStructure(this, desc);
	}
	inline void CommandList::WriteAccelerationStructureProperties(const AccelerationStructurePropertiesDesc& desc) noexcept {
		if (auto* sink = notes::For(*this)) sink->Other("acceleration structure properties", desc.accelerationStructures.size);
		vt->writeAccelerationStructureProperties(this, desc);
	}
	inline void CommandList::TraceRays(const RayTracingDispatchDesc& desc) noexcept {
		if (auto* sink = notes::For(*this)) sink->TraceRays(desc);
		vt->traceRays(this, desc);
	}
	inline void CommandList::TraceRaysIndirect(const RayTracingDispatchIndirectDesc& desc) noexcept {
		if (auto* sink = notes::For(*this)) sink->TraceRaysIndirect(desc);
		vt->traceRaysIndirect(this, desc);
	}
	inline void CommandList::ExecuteIndirectRtasOperations(const RayTracingRtasOperationDesc* descs, uint32_t count) noexcept {
		if (auto* sink = notes::For(*this)) sink->Other("acceleration structure operations", count);
		if (vt->executeIndirectRtasOperations) vt->executeIndirectRtasOperations(this, descs, count);
	}
	inline void CommandList::BuildOpacityMicromapArrays(const RayTracingOpacityMicromapArrayBuildDesc* descs, uint32_t count) noexcept {
		if (auto* sink = notes::For(*this)) sink->Other("micromap array builds", count);
		if (vt->buildOpacityMicromapArrays) vt->buildOpacityMicromapArrays(this, descs, count);
	}
	inline void CommandList::ExecuteIndirect(CommandSignatureHandle sig, ResourceHandle argBuf, uint64_t argOff, ResourceHandle cntBuf, uint64_t cntOff, uint32_t maxCount) noexcept {
		if (auto* sink = notes::For(*this)) sink->ExecuteIndirect(sig, argBuf, argOff, cntBuf, cntOff, maxCount);
		vt->executeIndirect(this, sig, argBuf, argOff, cntBuf, cntOff, maxCount);
	}
	inline void CommandList::PreprocessIndirect(CommandList& state, CommandSignatureHandle sig, ResourceHandle argBuf, uint64_t argOff, ResourceHandle cntBuf, uint64_t cntOff, uint32_t maxCount) noexcept {
		if (auto* sink = notes::For(*this)) sink->PreprocessIndirect(sig, argBuf, argOff, cntBuf, cntOff, maxCount);
		if (vt->preprocessIndirect) vt->preprocessIndirect(this, state, sig, argBuf, argOff, cntBuf, cntOff, maxCount);
	}
	inline void CommandList::SetDescriptorHeaps(DescriptorHeapHandle csu, std::optional<DescriptorHeapHandle> samp) noexcept {
		if (auto* sink = notes::For(*this)) sink->Heaps(csu, samp ? *samp : DescriptorHeapHandle{});
		vt->setDescriptorHeaps(this, csu, samp);
	}
	inline void CommandList::ClearUavUint(const UavClearInfo& i, const UavClearUint& v) noexcept {
		if (auto* sink = notes::For(*this)) sink->ClearUav(i, v.v, false);
		vt->clearUavUint(this, i, v);
	}
	inline void CommandList::CopyTextureToBuffer(const BufferTextureCopyFootprint& r) noexcept {
		if (auto* sink = notes::For(*this)) sink->CopyTextureBuffer(r, false);
		vt->copyTextureToBuffer(this, r);
	}
	inline void CommandList::CopyBufferToTexture(const BufferTextureCopyFootprint& r) noexcept {
		if (auto* sink = notes::For(*this)) sink->CopyTextureBuffer(r, true);
		vt->copyBufferToTexture(this, r);
	}
	inline void CommandList::ClearUavFloat(const UavClearInfo& i, const UavClearFloat& v) noexcept {
		if (auto* sink = notes::For(*this)) sink->ClearUav(i, reinterpret_cast<const uint32_t*>(v.v), true);
		vt->clearUavFloat(this, i, v);
	}
	inline void CommandList::CopyTextureRegion(const TextureCopyRegion& dst, const TextureCopyRegion& src) noexcept {
		if (auto* sink = notes::For(*this)) sink->CopyTexture(dst, src);
		vt->copyTextureRegion(this, dst, src);
	}
	inline void CommandList::CopyBufferRegion(ResourceHandle dst, uint64_t dstOffset, ResourceHandle src, uint64_t srcOffset, uint64_t numBytes) noexcept {
		if (auto* sink = notes::For(*this)) sink->CopyBuffer(dst, dstOffset, src, srcOffset, numBytes);
		vt->copyBufferRegion(this, dst, dstOffset, src, srcOffset, numBytes);
	}
	inline void CommandList::WriteTimestamp(QueryPoolHandle p, uint32_t idx, Stage s) noexcept { vt->writeTimestamp(this, p, idx, s); }
	inline void CommandList::BeginQuery(QueryPoolHandle p, uint32_t idx) noexcept { vt->beginQuery(this, p, idx); }
	inline void CommandList::EndQuery(QueryPoolHandle p, uint32_t idx) noexcept { vt->endQuery(this, p, idx); }
	inline void CommandList::ResolveQueryData(QueryPoolHandle p, uint32_t first, uint32_t count, ResourceHandle dst, uint64_t off) noexcept {
		vt->resolveQueryData(this, p, first, count, dst, off);
	}
	inline void CommandList::ResetQueries(QueryPoolHandle p, uint32_t first, uint32_t count) noexcept {
		vt->resetQueries(this, p, first, count);
	}
	inline void CommandList::PushConstants(ShaderStage stages,
		uint32_t set, uint32_t binding,
		uint32_t dstOffset32, uint32_t num32,
		const uint32_t* data) noexcept {
		if (num32 && data)
			if (auto* sink = notes::For(*this)) sink->PushConstants(set, binding, dstOffset32, data, num32);
		vt->pushConstants(this, stages, set, binding, dstOffset32, num32, data);
	}
	inline void CommandList::PushConstants(ShaderStage stages,
		uint32_t set, uint32_t binding,
		uint32_t dstOffset32, uint32_t num32,
		const float* data) noexcept {
		if (num32 && data)
			if (auto* sink = notes::For(*this)) sink->PushConstants(set, binding, dstOffset32, reinterpret_cast<const uint32_t*>(data), num32);
		vt->pushConstants(this, stages, set, binding, dstOffset32, num32, data);
	}
	inline void CommandList::SetPrimitiveTopology(PrimitiveTopology t) noexcept {
		if (auto* sink = notes::For(*this)) sink->Topology(t);
		vt->setPrimitiveTopology(this, t);
	}
	inline void CommandList::SetName(const char* n) noexcept { vt->setName(this, n); }
	inline void CommandList::DispatchMesh(uint32_t x, uint32_t y, uint32_t z) noexcept {
		if (auto* sink = notes::For(*this)) sink->DispatchMesh(x, y, z);
		vt->dispatchMesh(this, x, y, z);
	}
	inline void CommandList::SetWorkGraph(const WorkGraphHandle& wg, const ResourceHandle& backingMemory, bool resetBackingMemory) noexcept {
		vt->setWorkGraph(this, wg, backingMemory, resetBackingMemory);
	}
	inline void CommandList::DispatchWorkGraph( const WorkGraphDispatchDesc& desc) noexcept {
		if (auto* sink = notes::For(*this)) sink->Other("work graph", 1);
		vt->dispatchWorkGraph(this, desc);
	}

	// Shader-visible descriptor heap capacities. The device is set up for min(preferred, what it supports); a device that
	// cannot reach the minimum does not support bindless and creation fails. The capacities a device was set up with are
	// reported in ShaderFeatureInfo (maxShaderVisibleResourceDescriptors / maxShaderVisibleSamplerDescriptors), and a
	// shader-visible heap larger than them cannot be created.
	struct DescriptorHeapCapacities {
		uint32_t preferredResources = 1000000;  // D3D12 resource binding tier 2
		uint32_t minResources = 65535;
		uint32_t preferredSamplers = 2048;      // D3D12's sampler heap limit
		uint32_t minSamplers = 256;
	};

	struct DeviceCreateInfo {
		Backend backend = Backend::D3D12;
		uint32_t framesInFlight = 3;
		DescriptorHeapCapacities descriptorHeapCapacities{};
		bool enableDebug = true;
		bool validateBarrierTransitions = false;
		// D3D12: small placed buffers share their heap's buffer (packing). Default: packed unless enableDebug is on, since the
		// debug layer tracks writes per resource and reads packed buffers written on two queues as one resource in flight on
		// both (BF-14). Forced: packed with the debug layer too, for tests that validate the packed path itself on one queue.
		enum class SmallBufferPacking : uint8_t { Default, Forced, Off };
		SmallBufferPacking smallBufferPacking = SmallBufferPacking::Default;
		// Enables the platform external-memory and external-timeline capabilities used
		// by multi-RHI applications. Backends fail creation when the requested
		// capabilities are unavailable instead of silently selecting a non-interoperable
		// device.
		bool enableExternalInterop = false;
		// Windows adapter LUID encoded as the unsigned 64-bit LowPart/HighPart bit
		// pattern. When requiredAdapterLuid is true, device creation must use the
		// matching physical adapter.
		uint64_t adapterLuid = 0;
		bool requireAdapterLuid = false;
		// Vulkan: the deviceUUID (VkPhysicalDeviceIDProperties) of the adapter another API or process uses. When
		// requireAdapterUuid is true, device creation must use the matching physical adapter: opaque handles are only shared
		// between devices of one UUID. The form for systems without LUIDs.
		uint8_t adapterUuid[16]{};
		bool requireAdapterUuid = false;
		// Optional borrowed IDXGIAdapter. D3D12 creation uses this exact adapter
		// instead of performing adapter selection. BasicRHI does not retain it.
		void* nativeAdapter = nullptr;
		DebugInstrumentationCreateInfo instrumentation{};
		// D3D12: request the preview shader models and clustered raytracing before the device
		// exists. They need a preview Agility SDK and Windows Developer Mode. When either is
		// missing the device is still created and reports the raytracing it does have.
		bool enablePreviewRayTracing = false;
		// Vulkan: native crash markers and fault reports (VK_AMD_buffer_marker, VK_NV_device_diagnostic_checkpoints,
		// VK_EXT_device_fault, whichever the device has), logged on device loss. BASICRHI_VK_CRASH_MARKERS=1 turns it on
		// too. Off by default: markers cost a write per command list boundary and debug label.
		// D3D12: turns on DRED auto-breadcrumbs, breadcrumb context and page-fault reports without the debug layer. The
		// DRED report is logged on device removal. SARP_D3D12_DRED=0 still turns DRED off.
		bool enableCrashMarkers = false;
		// Vulkan: VK_EXT_debug_utils without the validation layer, so command buffers carry the debug labels and objects
		// their names. Profilers (RGP, Nsight) then show pass names. enableDebug implies it. D3D12 issues its events always.
		bool enableDebugLabels = false;
		// D3D12: a borrowed ID3D12DeviceFactory (from ID3D12SDKConfiguration1::CreateDeviceFactory). BasicRHI then creates
		// the device, the debug layer and the DRED settings through it, instead of through the process's D3D12 runtime.
		// A DLL host uses it to load an Agility SDK: only an executable can export D3D12SDKVersion. BasicRHI keeps a
		// reference for the device's lifetime. Null uses the process's runtime.
		void* d3d12DeviceFactory = nullptr;
		// D3D12: called with the new ID3D12Device before BasicRHI makes anything on it. Nsight Aftermath is initialized there.
		// Null calls nothing.
		void (*d3d12DeviceCreated)(void* device) = nullptr;
		// Vulkan: VkApplicationInfo::pEngineName of the instance BasicRHI creates. Null keeps "BasicRHI". Drivers match
		// application profiles on it: NVIDIA's profile for "DXVK" forces SDR composition, so an HDR host that runs DXVK as a
		// guest passes "DXVK_HDR".
		const char* vulkanEngineName = nullptr;
		// The on-disk pipeline cache's file (UTF-8 path). Null, the default, leaves the cache off. See
		// Device::OpenPipelineCache.
		const char* pipelineCachePath = nullptr;
		// Vulkan: a guest API that will share the device (DXVK, through vulkan::ShareVulkanDevice) adds what it needs. Each
		// callback runs on the creating thread right before vkCreateInstance and vkCreateDevice, with the create info BasicRHI
		// built (a VkInstanceCreateInfo* and a VkDeviceCreateInfo*). It may append extensions and queues and chain or OR feature
		// structs; what it points to must live until CreateVulkanDevice returns. It returns false to abort: CreateVulkanDevice
		// then destroys what it created and returns Result::Failed. BasicRHI reads its extension flags and enabled features
		// from the create infos the callbacks leave, so what a callback adds counts as enabled. Null adds nothing.
		struct VulkanCreateHooks {
			void* user = nullptr;
			bool (*instance)(void* user, void* vkInstanceCreateInfo) = nullptr;
			bool (*device)(void* user, void* vkInstance, void* vkPhysicalDevice, void* vkDeviceCreateInfo) = nullptr;
		};
		const VulkanCreateHooks* vulkanCreateHooks = nullptr;
		// Streamline that the application initialized itself (BasicRHI built with BASICRHI_ENABLE_STREAMLINE). interposer is the
		// sl.interposer.dll module the host loaded and called slInit on, with sl::PreferenceFlags::eUseManualHooking. features are the
		// sl::Feature values it loaded. BasicRHI then skips its own slInit and slShutdown, and takes the union of those features'
		// requirements: their instance and device extensions, Vulkan 1.2 and 1.3 features, and extra graphics, compute and optical-flow
		// queues. After that it does as with its own Streamline: on Vulkan slSetVulkanInfo and the swap chain through Streamline's
		// proxies, on D3D12 slSetD3DDevice and the upgraded factory and device. pluginDirectory holds sl.common.dll, whose command hooks
		// the Vulkan backend calls. A feature whose requirements cannot be read, or that needs more graphics queues than the
		// Vulkan device has spare, is left out, and logged (vulkan::StreamlineLacksQueues). Null: as before, BasicRHI's own Streamline
		// when the device is created with enableStreamlineInterposer.
		struct StreamlineHost {
			void* interposer = nullptr;
			const uint32_t* features = nullptr;
			uint32_t featureCount = 0;
			const wchar_t* pluginDirectory = nullptr;
		};
		const StreamlineHost* streamlineHost = nullptr;
		// Vulkan: the binding models BasicRHI may pick from (vulkan::BindingModelBits). 0 allows every one.
		uint32_t vulkanBindingModels = 0;
		// Vulkan: at most this many queues of each family are used, for testing: it plays a device with fewer queues. 0 uses them all.
		uint32_t vulkanQueuesPerFamily = 0;
		// Vulkan: what a guest sharing the device takes from its descriptor budgets (vulkan::BindingRequirements' host counts:
		// DXVK's 2048-sampler pool and its descriptor buffers), so that the two together fit.
		uint32_t vulkanGuestSamplerObjects = 0;
		uint64_t vulkanGuestResourceDescriptorBufferBytes = 0;
		uint64_t vulkanGuestSamplerDescriptorBufferBytes = 0;
		// Vulkan: a host's checkpoint markers, as an adopted device's AdoptedVulkanDeviceInfo::Diagnostics. With crash markers on and
		// VK_NV_device_diagnostic_checkpoints enabled, every debug label also sets a checkpoint whose marker the callback returns
		// (Nsight Aftermath resolves those in its dump), and the native markers leave NV checkpoints to the host. Null adds none.
		const void* (*vulkanRegisterCheckpoint)(void* user, const char* name) noexcept = nullptr;
		void* vulkanCheckpointUser = nullptr;
		bool vulkanDetailedCheckpoints = false;
		// Vulkan: when the transfer-only family has a single queue, keep it for Device::CreateQueue(QueueKind::Copy) (a dedicated
		// uploader) and let the primary copy kind alias the graphics queue, as an adopted device does without a spare queue. The
		// transfer family stays in Concurrent resources' sharing. Without a transfer-only family, a compute family's queue beyond the
		// primary one is kept the same way, or the primary one itself when no queue is free (the compute kind then aliases the
		// graphics queue). On a device with one queue in all, it shares that queue, and BasicRHI holds a batch back on the CPU until
		// the signals it waits for were submitted. False: the primary copy kind takes the transfer queue, and CreateQueue finds no other.
		bool vulkanSpareSingleCopyQueue = false;
	};

	// Accepts any blob exposing GetBufferPointer/GetBufferSize (ID3DBlob, IDxcBlob) without
	// making rhi.h depend on the D3D headers.
	template <class Blob>
	static inline ShaderBinary DXIL(Blob* blob) {
		return { blob ? blob->GetBufferPointer() : nullptr,
				 blob ? static_cast<uint32_t>(blob->GetBufferSize()) : 0u };
	}

	inline CommandAllocatorPtr MakeCommandAllocatorPtr(const Device* d, CommandAllocator ca, std::shared_ptr<void> keepAlive = {}) noexcept {
		return CommandAllocatorPtr(
			*d, ca,
			// Destroy
			[](Device& dev, CommandAllocator& p) noexcept { if (dev && p) dev.DestroyCommandAllocator(&p); },
			std::move(keepAlive)
		);
	}

	inline CommandListPtr MakeCommandListPtr(const Device* d, CommandList cl, std::shared_ptr<void> keepAlive = {}) noexcept {
		return CommandListPtr(
			*d, cl,
			[](Device& dev, CommandList& p) noexcept { if (dev && p) dev.DestroyCommandList(&p); },
			std::move(keepAlive)
		);
	}

	inline SwapchainPtr MakeSwapchainPtr(const Device* d, Swapchain sc, std::shared_ptr<void> keepAlive = {}) noexcept {
		return SwapchainPtr(
			*d, sc,
			[](Device& dev, Swapchain& p) noexcept { if (dev && p) dev.DestroySwapchain(&p); },
			std::move(keepAlive)
		);
	}

	inline DevicePtr MakeDevicePtr(const Device* d, std::shared_ptr<void> lifetimeHandle) noexcept {
		return DevicePtr(
			*d,
			// DestroyFn for Device ignores the Device& parameter and calls destroy on the object itself.
			[](Device& /*ignored*/, Device& self) noexcept {
				if (self && self.IsValid()) self.Destroy();
			},
			std::move(lifetimeHandle)
		);
	}

	inline ResourcePtr MakeTexturePtr(const Device* d, Resource r, std::shared_ptr<void> keepAlive = {}) noexcept {
		return ResourcePtr(
			*d, r,
			[](Device& dev, Resource& p) noexcept { if (dev && p) dev.DestroyTexture(p.GetHandle()); },
			std::move(keepAlive)
		);
	}

	inline ResourcePtr MakeBufferPtr(const Device* d, Resource r, std::shared_ptr<void> keepAlive = {}) noexcept {
		return ResourcePtr(
			*d, r,
			[](Device& dev, Resource& p) noexcept { if (dev && p) dev.DestroyBuffer(p.GetHandle()); },
			std::move(keepAlive)
		);
	}

	inline AccelerationStructurePtr MakeAccelerationStructurePtr(const Device* d, AccelerationStructure a, std::shared_ptr<void> keepAlive = {}) noexcept {
		return AccelerationStructurePtr(
			*d, a,
			[](Device& dev, AccelerationStructure& p) noexcept { if (dev && p) dev.DestroyAccelerationStructure(p.GetHandle()); },
			std::move(keepAlive)
		);
	}

	inline QueryPoolPtr MakeQueryPoolPtr(const Device* d, QueryPool h, std::shared_ptr<void> keepAlive = {}) noexcept {
		return QueryPoolPtr(
			*d, h,
			[](Device& dev, QueryPool& hh) noexcept { if (dev) dev.DestroyQueryPool(hh.GetHandle()); },
			std::move(keepAlive)
		);
	}

	inline PipelinePtr MakePipelinePtr(const Device* d, Pipeline h, std::shared_ptr<void> keepAlive = {}) noexcept {
		return PipelinePtr(
			*d, h,
			[](Device& dev, Pipeline& hh) noexcept { if (dev) dev.DestroyPipeline(hh.GetHandle()); },
			std::move(keepAlive)
		);
	}

	inline WorkGraphPtr MakeWorkGraphPtr(const Device* d, WorkGraph h, std::shared_ptr<void> keepAlive = {}) noexcept {
		return WorkGraphPtr(
			*d, h,
			[](Device& dev, WorkGraph& hh) noexcept { if (dev) dev.DestroyWorkGraph(hh.GetHandle()); },
			std::move(keepAlive)
		);
	}

	inline PipelineLayoutPtr MakePipelineLayoutPtr(const Device* d, PipelineLayout h, std::shared_ptr<void> keepAlive = {}) noexcept {
		return PipelineLayoutPtr(
			*d, h,
			[](Device& dev, PipelineLayout& hh) noexcept { if (dev) dev.DestroyPipelineLayout(hh.GetHandle()); },
			std::move(keepAlive)
		);
	}

	inline CommandSignaturePtr MakeCommandSignaturePtr(const Device* d, CommandSignature h, std::shared_ptr<void> keepAlive = {}) noexcept {
		return CommandSignaturePtr(
			*d, h,
			[](Device& dev, CommandSignature& hh) noexcept { if (dev) dev.DestroyCommandSignature(hh.GetHandle()); },
			std::move(keepAlive)
		);
	}

	inline IndirectPipelineSetPtr MakeIndirectPipelineSetPtr(const Device* d, IndirectPipelineSet h, std::shared_ptr<void> keepAlive = {}) noexcept {
		return IndirectPipelineSetPtr(
			*d, h,
			[](Device& dev, IndirectPipelineSet& hh) noexcept { if (dev) dev.DestroyIndirectPipelineSet(hh.GetHandle()); },
			std::move(keepAlive)
		);
	}

	inline DescriptorHeapPtr MakeDescriptorHeapPtr(const Device* d, DescriptorHeap h, std::shared_ptr<void> keepAlive = {}) noexcept {
		return DescriptorHeapPtr(
			*d, h,
			[](Device& dev, DescriptorHeap& hh) noexcept { if (dev) dev.DestroyDescriptorHeap(hh.GetHandle()); },
			std::move(keepAlive)
		);
	}

	inline TimelinePtr MakeTimelinePtr(const Device* d, Timeline h, std::shared_ptr<void> keepAlive = {}) noexcept {
		return TimelinePtr(
			*d, h,
			[](Device& dev, Timeline& hh) noexcept { if (dev) dev.DestroyTimeline(hh.GetHandle()); },
			std::move(keepAlive)
		);
	}

	inline HeapPtr MakeHeapPtr(const Device* d, Heap h, std::shared_ptr<void> keepAlive = {}) noexcept {
		return HeapPtr(
			*d, h,
			[](Device& dev, Heap& hh) noexcept { if (dev) dev.DestroyHeap(hh.GetHandle()); },
			std::move(keepAlive)
		);
	}

	inline void name_buffer(Device* d, ResourceHandle h, const char* n) noexcept {
		if (d && d->vt && d->vt->setNameBuffer) d->vt->setNameBuffer(d, h, n);
	}
	inline void name_texture(Device* d, ResourceHandle h, const char* n) noexcept {
		if (d && d->vt && d->vt->setNameTexture) d->vt->setNameTexture(d, h, n);
	}
	inline void name_pipeline(Device* d, PipelineHandle h, const char* n) noexcept {
		if (d && d->vt && d->vt->setNamePipeline) d->vt->setNamePipeline(d, h, n);
	}
	inline void name_layout(Device* d, PipelineLayoutHandle h, const char* n) noexcept {
		if (d && d->vt && d->vt->setNamePipelineLayout) d->vt->setNamePipelineLayout(d, h, n);
	}
	inline void name_cmdsig(Device* d, CommandSignatureHandle h, const char* n) noexcept {
		if (d && d->vt && d->vt->setNameCommandSignature) d->vt->setNameCommandSignature(d, h, n);
	}
	inline void name_heap(Device* d, DescriptorHeapHandle h, const char* n) noexcept {
		if (d && d->vt && d->vt->setNameDescriptorHeap) d->vt->setNameDescriptorHeap(d, h, n);
	}
	inline void name_sampler(Device* d, SamplerHandle h, const char* n) noexcept {
		if (d && d->vt && d->vt->setNameSampler) d->vt->setNameSampler(d, h, n);
	}
	inline void name_timeline(Device* d, TimelineHandle h, const char* n) noexcept {
		if (d && d->vt && d->vt->setNameTimeline) d->vt->setNameTimeline(d, h, n);
	}
	inline void name_heap(Device* d, HeapHandle h, const char* n) noexcept {
		if (d && d->vt && d->vt->setNameHeap) d->vt->setNameHeap(d, h, n);
	}

	rhi::Result CreateD3D12Device(const DeviceCreateInfo& ci, DevicePtr& outPtr, bool enableStreamlineInterposer = false) noexcept; // implemented in rhi_dx12.cpp
	// Starts Streamline's slInit (about a second, no device needed) on a background thread; the next D3D12 device
	// created with Streamline takes the result. Call it from the thread that will create the device, and only when
	// that device will use Streamline. Implemented in rhi_dx12.cpp.
	void PrewarmD3D12Streamline() noexcept;
	rhi::Result CreateVulkanDevice(const DeviceCreateInfo& ci, DevicePtr& outPtr, bool enableStreamlineInterposer = false) noexcept; // implemented in rhi_vulkan.cpp

	namespace vulkan {
		/**
		 * The calling thread's label for the graphics pipelines it creates next (null clears it). With DXVK_PIPELINE_STATS set and
		 * VK_KHR_pipeline_executable_properties enabled, each graphics pipeline captures its statistics (registers, spills) and logs
		 * them under this label; with BASICRHI_VK_DUMP_ISA=<dir>, every pipeline's internal representations (the driver's ISA) are
		 * written under it (README, "The driver's compiled shaders"). Implemented in rhi_vulkan.cpp.
		 */
		void set_pipeline_statistics_label(const char* label) noexcept;
	}

	// Diagnostics: while set, a command list's descriptor heap bind of the heaps its last bind emitted emits nothing (Vulkan; recordings
	// made while set). Timing only.
	inline std::atomic<bool>& DiagnosticDedupeHeapBinds() {
		static std::atomic<bool> dedupe{ false };
		return dedupe;
	}

	// Diagnostics: while set, command lists record no global (memory) barrier (Vulkan). Unsafe: timing runs whose lists access nothing only.
	inline std::atomic<bool>& DiagnosticSkipGlobalBarriers() {
		static std::atomic<bool> skip{ false };
		return skip;
	}

	// A lost device, as BasicRHI saw it. The strings live only for the callback's duration.
	struct DeviceLossInfo {
		const char* backend = "";      // "vulkan" or "d3d12"
		const char* where = "";        // the path that saw the loss
		uint64_t faultAddress = 0;     // VK_EXT_device_fault's first address; 0 when none
		const char* faultKind = "";    // what the address was ("invalid read", ...); empty when none
		const char* markers = "";      // the crash markers' summary: the lists still in flight; empty when none
	};
	using DeviceLossCallback = void (*)(const DeviceLossInfo&);

	inline std::atomic<DeviceLossCallback>& DeviceLossCallbackSlot() noexcept {
		static std::atomic<DeviceLossCallback> callback{ nullptr };
		return callback;
	}

	// The host's callback for a lost device: called once per device, after BasicRHI logged the loss, from the thread that saw it.
	inline void SetDeviceLossCallback(DeviceLossCallback callback) noexcept { DeviceLossCallbackSlot().store(callback, std::memory_order_release); }

	// The device-loss reports running now. A report logs the crash markers, the fault (Vulkan's device fault, D3D12's DRED) and then
	// calls the host's callback; reading the fault can take a few seconds while the driver finishes the loss.
	inline std::atomic<uint32_t>& DeviceLossReportsRunning() noexcept {
		static std::atomic<uint32_t> running{ 0 };
		return running;
	}

	// The loss reports this thread runs: it never waits for its own.
	inline uint32_t& DeviceLossReportsOnThread() noexcept {
		thread_local uint32_t depth = 0;
		return depth;
	}

	// Backends: held across a loss report, from before the backend checks whether another thread already reports the loss, so a
	// waiter sees the first report as running even when a later thread saw the loss first.
	struct DeviceLossReportScope {
		DeviceLossReportScope() noexcept {
			++DeviceLossReportsOnThread();
			DeviceLossReportsRunning().fetch_add(1, std::memory_order_acq_rel);
		}
		~DeviceLossReportScope() {
			--DeviceLossReportsOnThread();
			DeviceLossReportsRunning().fetch_sub(1, std::memory_order_acq_rel);
			DeviceLossReportsRunning().notify_all();
		}
		DeviceLossReportScope(const DeviceLossReportScope&) = delete;
		DeviceLossReportScope& operator=(const DeviceLossReportScope&) = delete;
	};

	/**
	 * @brief Returns once no device-loss report is running. For a host about to end the process on an error that may follow from a
	 * lost device, so the report reaches the log first. Returns at once when none started. On a thread that is running a report it returns at once.
	 */
	inline void WaitForDeviceLossReports() noexcept {
		if (DeviceLossReportsOnThread() != 0) return;
		auto& running = DeviceLossReportsRunning();
		for (uint32_t now = running.load(std::memory_order_acquire); now != 0; now = running.load(std::memory_order_acquire))
			running.wait(now, std::memory_order_acquire);
	}

	// Backends: reports a loss to the host's callback, if any.
	inline void NotifyDeviceLoss(const DeviceLossInfo& info) noexcept {
		if (const auto callback = DeviceLossCallbackSlot().load(std::memory_order_acquire)) {
			try {
				callback(info);
			} catch (...) {
			}
		}
	}

	/**
	 * @brief A diagnostic census of what command lists record, summed per submission (Vulkan backend). Off by default; while off
	 * a recording command pays one atomic load. A list takes the label its recording thread set (SetLabel) at its first counted
	 * command; Queue::Submit adds each list's counts to its label's row, so a list submitted again counts again.
	 */
	namespace census {
		struct Counts {
			uint64_t lists = 0;                   // list submissions
			uint64_t passBegins = 0;              // render passes begun
			uint64_t sameAttachmentPasses = 0;    // begun on the same attachments as the list's previous pass
			uint64_t sameAttachmentNoBarrier = 0; // ...with no barrier recorded since that pass
			uint64_t colorAttachments = 0, depthAttachments = 0;
			uint64_t loadOpLoad = 0, loadOpClear = 0, loadOpDontCare = 0;
			uint64_t storeOpStore = 0, storeOpDontCare = 0;
			uint64_t generalAttachments = 0;      // attachments of images kept in GENERAL
			uint64_t barrierCalls = 0;            // pipeline barrier commands recorded
			uint64_t imageBarriers = 0;
			uint64_t imageLayoutChanges = 0;      // old layout differs from the new one
			uint64_t imageSameState = 0;          // same access and layout before and after (ordering only)
			uint64_t imageOntoPreviousPass = 0;   // on an attachment of the list's previous render pass
			uint64_t bufferBarriers = 0, memoryBarriers = 0;
			uint64_t draws = 0, dispatches = 0, copies = 0;
			uint64_t leadingBarrierCalls = 0;     // barrier commands before the list's first pass, dispatch, copy or clear
			uint64_t adjacentBarrierCalls = 0;    // barrier commands right after another one, with no work between

			void Add(const Counts& o) noexcept {
				uint64_t* a = &lists;
				const uint64_t* b = &o.lists;
				for (size_t i = 0; i < sizeof(Counts) / sizeof(uint64_t); ++i) a[i] += b[i];
			}
		};
		inline std::atomic<bool>& EnabledFlag() noexcept {
			static std::atomic<bool> enabled{ false };
			return enabled;
		}
		inline bool Enabled() noexcept { return EnabledFlag().load(std::memory_order_relaxed); }
		inline void Enable(bool on) noexcept { EnabledFlag().store(on, std::memory_order_relaxed); }
		inline std::string& ThreadLabel() noexcept {
			thread_local std::string label;
			return label;
		}
		// The label of lists this thread records from now on (a list keeps the one it took at its first counted command).
		inline void SetLabel(const char* label) noexcept {
			if (Enabled()) ThreadLabel().assign(label ? label : "");
		}
		struct Totals {
			std::mutex mutex;
			std::unordered_map<std::string, Counts> rows;
		};
		inline Totals& GlobalTotals() noexcept {
			static Totals totals;
			return totals;
		}
		inline void AddSubmitted(const std::string& label, const Counts& counts) noexcept {
			auto& totals = GlobalTotals();
			std::scoped_lock lock(totals.mutex);
			auto& row = totals.rows[label];
			row.Add(counts);
			++row.lists;
		}
		// The rows since the last call, by label.
		inline std::unordered_map<std::string, Counts> Take() {
			auto& totals = GlobalTotals();
			std::scoped_lock lock(totals.mutex);
			return std::exchange(totals.rows, {});
		}
	}

	/**
	 * @brief A diagnostic trace of every queue submission (Vulkan backend). Off by default; while off a submission pays one atomic
	 * load. Each record holds the CPU time around the driver call (QueryPerformanceCounter ticks), the queue, the command lists by
	 * handle, and the timeline waits and signals. While on, the backend also samples the GPU clock against the CPU clock now and
	 * then (VK_EXT_calibrated_timestamps), so a reader can place GPU timestamps on the CPU clock.
	 */
	namespace submittrace {
		enum class Kind : uint8_t { Submit, PresentRelay, Present, Acquire };
		struct Point {
			uint32_t timeline = 0;  // the timeline handle's index
			uint64_t value = 0;
		};
		struct Record {
			int64_t cpuBegin = 0, cpuEnd = 0;  // QueryPerformanceCounter ticks before and after the driver call
			uint32_t queueKind = 0;            // QueueKind
			uint32_t queueFamily = 0;
			uint32_t thread = 0;               // the submitting thread's id
			Kind kind = Kind::Submit;
			std::vector<uint64_t> lists;       // CommandList handles, in submission order
			std::vector<std::string> names;    // each list's SetName, in the order of lists
			uint64_t serial = 0;               // a Submit's number, which its GpuTime names; 0 for the other kinds
			// With the command census on (rhi::census) as well: each list's census label and counts, in the order of lists.
			std::vector<std::string> labels;
			std::vector<census::Counts> counts;
			std::vector<Point> waits, signals;
		};
		// When a Submit ran on the GPU: timestamps around and between its lists, in device ticks
		// (Log::timestampPeriod nanoseconds each). Added once the queue finished the submission, so later than its Record.
		struct GpuTime {
			uint64_t serial = 0;
			uint64_t begin = 0, end = 0;
			// Every mark: before each list and after the last, each when everything before it on the queue finished. List i
			// ran from marks[i] to marks[i + 1].
			std::vector<uint64_t> marks;
		};
		struct Calibration {
			uint64_t gpu = 0;        // the device's timestamp, in its ticks
			int64_t cpu = 0;         // QueryPerformanceCounter ticks at the same moment
			uint64_t deviation = 0;  // the driver's maximum deviation, in nanoseconds
		};
		inline std::atomic<bool>& EnabledFlag() noexcept {
			static std::atomic<bool> enabled{ false };
			return enabled;
		}
		inline bool Enabled() noexcept { return EnabledFlag().load(std::memory_order_relaxed); }
		inline void Enable(bool on) noexcept { EnabledFlag().store(on, std::memory_order_relaxed); }
		struct Log {
			std::mutex mutex;
			std::vector<Record> records;
			std::vector<Calibration> calibrations;
			std::vector<GpuTime> gpuTimes;
			double timestampPeriod = 0.0;  // nanoseconds per device tick; 0 until the backend sets it
			std::unordered_map<uint32_t, std::string> timelineNames;  // by handle index, as the timelines were made
		};
		inline Log& GlobalLog() noexcept {
			static Log log;
			return log;
		}
		inline void Add(Record&& record) noexcept {
			try {
				auto& log = GlobalLog();
				std::scoped_lock lock(log.mutex);
				log.records.push_back(std::move(record));
			} catch (...) {
			}
		}
		inline void AddGpuTime(const GpuTime& time, double period) noexcept {
			try {
				auto& log = GlobalLog();
				std::scoped_lock lock(log.mutex);
				log.gpuTimes.push_back(time);
				log.timestampPeriod = period;
			} catch (...) {
			}
		}
		inline void AddCalibration(const Calibration& calibration) noexcept {
			try {
				auto& log = GlobalLog();
				std::scoped_lock lock(log.mutex);
				log.calibrations.push_back(calibration);
			} catch (...) {
			}
		}
		// Timelines are named as they are made, whether the trace is on or not, so a trace started later can name them.
		inline void NameTimeline(uint32_t index, const char* name) noexcept {
			try {
				auto& log = GlobalLog();
				std::scoped_lock lock(log.mutex);
				log.timelineNames[index] = name ? name : "";
			} catch (...) {
			}
		}
		// The records and calibrations since the last call.
		inline void Take(std::vector<Record>& records, std::vector<Calibration>& calibrations) {
			auto& log = GlobalLog();
			std::scoped_lock lock(log.mutex);
			records = std::exchange(log.records, {});
			calibrations = std::exchange(log.calibrations, {});
		}
		// As Take, with the GPU times since the last call and the device's tick length.
		inline void Take(std::vector<Record>& records, std::vector<Calibration>& calibrations, std::vector<GpuTime>& gpuTimes, double& timestampPeriod) {
			auto& log = GlobalLog();
			std::scoped_lock lock(log.mutex);
			records = std::exchange(log.records, {});
			calibrations = std::exchange(log.calibrations, {});
			gpuTimes = std::exchange(log.gpuTimes, {});
			timestampPeriod = log.timestampPeriod;
		}
		inline std::unordered_map<uint32_t, std::string> TimelineNames() {
			auto& log = GlobalLog();
			std::scoped_lock lock(log.mutex);
			return log.timelineNames;
		}
	}

}
#include "rhi_memory_tap.h"
