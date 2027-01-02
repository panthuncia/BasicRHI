#pragma once
#include <cstdint>

enum class FeatureInfoStructType : uint64_t {
    AdapterInfo = 1,
    Architecture = 2,
    Features = 3,
    MeshShaders = 4,
    RayTracing = 5,
    ShadingRate = 6,
    EnhancedBarriers = 7,
	ResourceAllocation = 8,
	WorkGraphs = 9,
	IndirectCommands = 10,
	FixedFunction = 11,
	CommandMemory = 12,
	LiveMemory = 13,
	DriverObjects = 14,
};

struct FeatureInfoHeader {
    FeatureInfoStructType sType{};
    FeatureInfoHeader* pNext = nullptr;

    // Caller sets these:
    uint32_t structSize = 0;
    uint32_t structVersion = 1;
};

enum class ShaderModel : uint16_t {
    Unknown = 0,
    SM_6_0, SM_6_1, SM_6_2, SM_6_3, SM_6_4, SM_6_5, SM_6_6, SM_6_7, SM_6_8, SM_6_9, SM_6_10,
};

// "quality level" enums that are RHI-defined (NOT necessarily DX tiers).
enum class MeshShaderLevel : uint8_t { None, Mesh, MeshPlusTask };
enum class RayTracingLevel : uint8_t { None, Pipeline, PipelinePlusQuery };
enum class RayTracingBackendTier : uint8_t { None, DXR_1_0, DXR_1_1, VulkanKHR, DXR_2_0 };
enum class ShadingRateLevel : uint8_t { None, PerDraw, Attachment };
enum class WorkGraphLevel : uint8_t { None, ComputeNodes, MeshNodes };

// ---------------- Caps structs ----------------

struct AdapterFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::AdapterInfo, nullptr, sizeof(AdapterFeatureInfo), 1 };

    char     name[128]{};
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;

    uint64_t dedicatedVideoMemory = 0;
    uint64_t dedicatedSystemMemory = 0;
    uint64_t sharedSystemMemory = 0;

    uint64_t driverVersion = 0;       // Vulkan's 32 bits, packed as the vendor does, or D3D12's four 16-bit parts from the highest down
    uint32_t apiVersion = 0;          // Vulkan's, 0 on D3D12
    float    timestampPeriodNs = 0.f; // Vulkan's, 0 on D3D12, where each queue has a frequency
};

struct ArchitectureFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::Architecture, nullptr, sizeof(ArchitectureFeatureInfo), 1 };

    // Video memory and system memory are one pool (an integrated GPU). A discrete GPU with resizable BAR is not UMA,
    // even though it has host-visible device-local memory.
    bool uma = false;
    // UMA, and the CPU's caches are coherent with the GPU. Never true without uma.
    bool cacheCoherentUMA = false;
    bool isolatedMMU = false;
    bool tileBasedRenderer = false;
};

struct ShaderFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::Features, nullptr, sizeof(ShaderFeatureInfo), 2 };

    // "How modern is the shader compiler/runtime path?"
    ShaderModel maxShaderModel = ShaderModel::Unknown;

    // (DX12 backend derives these from ResourceBindingTier/ResourceHeapTier internally.)
    bool unifiedResourceHeaps = false;       // "heap tier 2"-like: heaps can back any resource types
    bool unboundedDescriptorTables = false;  // "binding tier 3"-like: very loose binding limits / unbounded tables

    // Shader capabilities
    bool waveOps = false;
    bool int64ShaderOps = false;
    bool barycentrics = false;
    bool derivativesInMeshAndTaskShaders = false;
    bool atomicInt64OnGroupShared = false;
    bool atomicInt64OnTypedResource = false;
    bool atomicInt64OnDescriptorHeapResources = false;

    // (structVersion 2) The largest shader-visible descriptor heaps the device was set up for (DescriptorHeapCapacities):
    // creating a larger one fails. 0: not reported (size heaps at DescriptorHeapCapacities' preferred values).
    uint32_t maxShaderVisibleResourceDescriptors = 0;
    uint32_t maxShaderVisibleSamplerDescriptors = 0;
};

struct MeshShaderFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::MeshShaders, nullptr, sizeof(MeshShaderFeatureInfo), 1 };

    bool meshShader = false;     // supports mesh shaders
    bool taskShader = false;     // supports task/amplification shaders
    bool derivatives = false;    // derivatives in mesh/task

    [[nodiscard]] constexpr MeshShaderLevel Level() const noexcept {
        if (!meshShader) return MeshShaderLevel::None;
        return taskShader ? MeshShaderLevel::MeshPlusTask : MeshShaderLevel::Mesh;
    }
};

struct RayTracingFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::RayTracing, nullptr, sizeof(RayTracingFeatureInfo), 4 };

    bool pipeline = false;   // RT pipeline + shader tables (DXR pipeline / VK ray_tracing_pipeline)
    bool rayQuery = false;   // inline ray queries (DXR 1.1-ish / VK ray_query)
    bool indirect = false;   // indirect trace support

    // Core acceleration structure support.
    bool accelerationStructure = false;
    bool accelerationStructureUpdate = false;
    bool accelerationStructureCompaction = false;
    bool accelerationStructureCopy = false;
    bool accelerationStructureSerialization = false;
    bool hostAccelerationStructureBuild = false;
    bool indirectAccelerationStructureBuild = false;

    // Pipeline and shader table support.
    bool pipelineLibrary = false;
    bool deferredHostOperations = false;
    bool shaderGroupHandleCaptureReplay = false;

    // Optional/newer features. These are false unless the backend can expose a real native path.
    bool opacityMicromap = false;
    bool shaderExecutionReordering = false;
    bool shaderExecutionReorderingActuallyReorders = false; // False means the calls are valid but do nothing.
    bool gpuRtasOperations = false;
    bool clusterAccelerationStructure = false;
    bool clusterTemplates = false;
    bool clusterTemplateIndexFetch = false;
    bool clusterAccelerationStructureSerialization = false;
    bool partitionedAccelerationStructure = false;
    bool partitionTranslation = false;
    bool partitionedAccelerationStructureSerialization = false;

    RayTracingBackendTier backendTier = RayTracingBackendTier::None;

    uint32_t shaderGroupHandleSize = 0;
    uint32_t shaderGroupHandleAlignment = 0;
    uint32_t shaderGroupBaseAlignment = 0;
    uint32_t shaderTableStrideAlignment = 0;
    uint32_t shaderTableMaxStride = 0;
    uint32_t maxRayRecursionDepth = 0;
    uint32_t maxRayDispatchWidth = 0;
    uint32_t maxRayDispatchHeight = 0;
    uint32_t maxRayDispatchDepth = 0;
    uint32_t maxGeometryCount = 0;
    uint32_t maxInstanceCount = 0;
    uint32_t maxPrimitiveCount = 0;
    uint64_t scratchAlignment = 0;
    uint64_t resultAlignment = 0;
    uint32_t maxClusterVertices = 0;
    uint32_t maxClusterTriangles = 0;
    uint32_t maxClusterGeometryIndex = 0;
    uint32_t maxClusterUniqueGeometryCount = 0;
    uint32_t maxPartitionCount = 0;
    uint64_t clusterScratchAlignment = 0;
    uint64_t clusterAlignment = 0;
    uint64_t clusterTemplateAlignment = 0;
    uint64_t clusterBottomLevelAlignment = 0;
    uint64_t clusterTemplateBoundsAlignment = 0;

    // (structVersion 4) A shader can read an acceleration structure from the resource descriptor heap: CreateShaderResourceView takes
    // SrvDim::AccelerationStruct. Not every Vulkan driver that has ray queries can hold one in the heap's binding model.
    // It says nothing about partitioned structures.
    bool accelerationStructureViews = false;

    [[nodiscard]] constexpr RayTracingLevel Level() const noexcept {
        if (!pipeline) return RayTracingLevel::None;
        return rayQuery ? RayTracingLevel::PipelinePlusQuery : RayTracingLevel::Pipeline;
    }
};

struct ShadingRateFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::ShadingRate, nullptr, sizeof(ShadingRateFeatureInfo), 1 };

    bool perDrawRate = false;          // choose rate per draw / pipeline
    bool attachmentRate = false;       // shading-rate image / attachment
    bool perPrimitiveRate = false;     // per-primitive shading rate (if supported)
    bool additionalRates = false;      // extra shading rates beyond the core set (DX12 has a bit)

    uint32_t tileSize = 0;             // only meaningful if attachmentRate == true

    [[nodiscard]] constexpr ShadingRateLevel Level() const noexcept {
        if (attachmentRate) return ShadingRateLevel::Attachment;
        if (perDrawRate)    return ShadingRateLevel::PerDraw;
        return ShadingRateLevel::None;
    }
};

struct EnhancedBarriersFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::EnhancedBarriers, nullptr, sizeof(EnhancedBarriersFeatureInfo), 1 };

    bool enhancedBarriers = false;
    bool relaxedFormatCasting = false;
};

struct ResourceAllocationFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::ResourceAllocation, nullptr, sizeof(ResourceAllocationFeatureInfo), 2 };

    bool gpuUploadHeapSupported = false;     // D3D12_OPTIONS16
    // The size of the memory heap that HeapType::GPUUpload allocations come from, 0 when there is none. With resizable BAR
    // it is about all of video memory. Without it, Vulkan devices still expose a BAR window of 256 MB or less, and
    // GPUUpload allocations are placed there; D3D12 has no GPU upload heap then.
    uint64_t gpuUploadHeapBytes = 0;
    bool tightAlignmentSupported = false;    // D3D12_TIGHT_ALIGNMENT tier >= 1

    bool createNotZeroedHeapSupported = false; // "heap flag create_not_zeroed" proxy (D3D12MA-style)

    // Whether small committed buffers are packed together, so the allocator makes buffers up to 32 KiB committed. No backend
    // sets it now. On Vulkan a committed buffer is its own vkAllocateMemory, rounded up to the driver's allocation granularity.
    // A committed D3D12 buffer is an implicit heap of 64 KiB or more; the D3D12 backend packs small placed buffers itself, as
    // ranges of a buffer over their heap, so on both the allocator places small buffers in its blocks.
    bool committedSmallBuffersPacked = false;

    // (structVersion 2) Device::CreateReservedBuffer and Queue::UpdateBufferTiles work, and a read of a tile without memory gives
    // zero while a write to it is dropped (D3D12: tiled resources tier 2 and up). Acceleration structures are the exception: they
    // must have memory wherever they are read or built. False on Vulkan, which has no backend for it yet.
    bool reservedBuffers = false;
};

struct WorkGraphFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::WorkGraphs, nullptr, sizeof(WorkGraphFeatureInfo), 1 };
    bool computeNodes = false;   // support for compute work graph nodes
    bool meshNodes = false;      // support for mesh work graph nodes, implies computeNodes
	
    [[nodiscard]] constexpr WorkGraphLevel Level() const noexcept {
        if (meshNodes) return WorkGraphLevel::MeshNodes;
		if (computeNodes) return WorkGraphLevel::ComputeNodes;
        return WorkGraphLevel::None;
    }
};

struct IndirectCommandsFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::IndirectCommands, nullptr, sizeof(IndirectCommandsFeatureInfo), 4 };

    bool constantArguments = false;    // Constant arguments in a command signature
    bool indexBufferArguments = false; // IndexBuffer arguments (D3D12 index buffer view layout)
    bool pipelineSets = false;         // IndirectPipelineSet and PipelineIndex arguments
    uint32_t maxPipelineSetCount = 0;  // largest IndirectPipelineSetDesc::maxPipelineCount
    bool vertexBufferArguments = false; // VertexBuffer arguments (D3D12 vertex buffer view layout)
    bool indirectBindings = false;     // LayoutRangeSource::IndirectIndex / IndirectAddress
    uint32_t maxSequenceCount = 0;     // largest max count of one ExecuteIndirect (Vulkan maxIndirectSequenceCount)
    // (structVersion 2) Bytes of a layout's root constants, counted from its first range in declaration order, that Constant
    // arguments may write. Vulkan's descriptor-buffer model pushes only that much (base-spec push constants) and keeps the rest
    // of a larger layout's constants in memory, so a command signature whose Constant argument reaches past it is refused.
    // 0: no limit beyond the layout's own.
    uint32_t constantArgumentBytes = 0;
    // (structVersion 3) ExecuteIndirect with a count buffer draws the count it reads (Vulkan's drawIndirectCount). Without it, a
    // single-draw signature draws its max count.
    bool countedDraws = false;
    // (structVersion 4) ConstantBuffer arguments: each command names constant buffers of the layout's PushAddress ranges by address.
    bool constantBufferArguments = false;
    // (structVersion 4) Such an argument costs less than the reads it saves a pixel stage, so a renderer should give every draw its
    // own constant buffers. Set only for hardware where that was measured: NVIDIA on D3D12. AMD runs root arguments of an
    // ExecuteIndirect through a slow path.
    bool fastConstantBufferArguments = false;
};

// Optional fixed-function pipeline and command list state (D3D11-style state that Vulkan gates behind features).
// Not a capability: what command recording holds now (Device::CommandMemoryStats). Each kind of scratch page is "held" while
// a list that recorded into it has not been reset, and "pooled" once a reset gave it back to the device for other lists.
// Zero where a backend does not count it (D3D12).
struct CommandMemoryFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::CommandMemory, nullptr, sizeof(CommandMemoryFeatureInfo), 1 };

    uint64_t commandPools = 0;     // command allocators alive (VkCommandPool)
    uint64_t commandLists = 0;     // command lists alive (VkCommandBuffer)
    // Emulated root constants' spilled data (host-visible pages a list pushes its constants into when they do not fit).
    uint64_t scratchPagesHeld = 0, scratchBytesHeld = 0;
    uint64_t scratchPagesPooled = 0, scratchBytesPooled = 0;
    // Device-generated commands' preprocess memory.
    uint64_t dgcPagesHeld = 0, dgcBytesHeld = 0;
    uint64_t dgcPagesPooled = 0, dgcBytesPooled = 0;
};

// Not a capability: the device memory the backend has allocated and not freed (Device::LiveMemoryStats), by where it was
// allocated and by memory kind. Process-wide. Zero where a backend does not count it (D3D12): check `counted`.
enum class LiveMemorySite : uint32_t { RootConstants, Preprocess, DescriptorHeaps, Buffers, Textures, Heaps, Imports, Other, Count };
enum class LiveMemoryKind : uint32_t { DeviceLocal, DeviceLocalHostVisible, System, Count };
struct LiveMemoryFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::LiveMemory, nullptr, sizeof(LiveMemoryFeatureInfo), 1 };

    bool counted = false;  // the backend keeps the ledger
    uint64_t bytes[static_cast<uint32_t>(LiveMemorySite::Count)][static_cast<uint32_t>(LiveMemoryKind::Count)]{};
    uint64_t allocations[static_cast<uint32_t>(LiveMemorySite::Count)][static_cast<uint32_t>(LiveMemoryKind::Count)]{};
};

// Not a capability: the driver objects the backend has alive (Device::DriverObjectStats), and the driver's own memory by object
// type and heap where the device reports it (Vulkan's VK_EXT_device_memory_report). Process-wide. Zero where a backend does
// not count them (D3D12): check `counted` and `memoryReport`.
struct DriverObjectsFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::DriverObjects, nullptr, sizeof(DriverObjectsFeatureInfo), 1 };

    bool counted = false;  // the backend counts its driver objects
    uint64_t pipelines = 0;
    uint64_t commandPools = 0;
    uint64_t commandBuffers = 0;
    uint64_t queryPools = 0;
    uint64_t queries = 0;

    // The device memory report's live totals, largest first. False where the device was not created with it.
    bool memoryReport = false;
    struct ReportEntry {
        char objectType[24]{};  // "pipeline", "command pool", ... or the VkObjectType value
        uint32_t heapIndex = 0;
        uint64_t count = 0;
        uint64_t bytes = 0;
    };
    static constexpr uint32_t kMaxReportEntries = 48;
    uint32_t reportEntries = 0;
    uint32_t reportEntriesLeftOut = 0;  // (type, heap) pairs past kMaxReportEntries
    ReportEntry report[kMaxReportEntries]{};
};

struct FixedFunctionFeatureInfo {
    FeatureInfoHeader header{ FeatureInfoStructType::FixedFunction, nullptr, sizeof(FixedFunctionFeatureInfo), 4 };

    bool dualSourceBlend = false;  // BlendFactor::Src1* (Vulkan dualSrcBlend)
    bool logicOp = false;          // BlendState::logicOpEnable (D3D12 OutputMergerLogicOp, Vulkan logicOp)
    bool depthClipDisable = false; // RasterState::depthClip = false (Vulkan depthClamp)
    uint32_t maxViewports = 1;     // CommandList::SetViewports / SetScissors count (Vulkan multiViewport, at most 16)
    // (structVersion 2) A secondary list may call SetViewports and SetScissors. Vulkan: true. D3D12: false (bundles inherit
    // them). Without it, record a pass that needs its own viewports or scissors inline rather than in secondaries.
    bool secondaryViewportScissor = false;
    // (structVersion 3) A pixel shader may write SV_StencilRef. Vulkan: VK_EXT_shader_stencil_export. D3D12:
    // PSSpecifiedStencilRefSupported.
    bool stencilExport = false;
    // (structVersion 4) CopyTextureRegion may copy between a depth texture and a colour texture of the same texel size: D16 and
    // R16_UNorm, D32 and R32_Float. D3D12: always. Vulkan: VK_KHR_maintenance8.
    bool depthColorCopies = false;
};
