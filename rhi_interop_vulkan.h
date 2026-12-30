#pragma once

#include "rhi.h"
#include "rhi_interop.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

#if __has_include("volk.h")
#include "volk.h"
#ifdef VOLK_NAMESPACE
using namespace volk;
#endif
#elif __has_include(<vulkan/vulkan.h>)
#include <vulkan/vulkan.h>
#endif

#if defined(VK_VERSION_1_0)

#define BASICRHI_HAS_VULKAN_HEADERS 1

namespace rhi::vulkan {

    struct Win32ExternalInteropCapabilities {
        bool memory = false;
        bool timeline = false;
        bool d3d12ResourceBuffers = false;
		bool d3d12ResourceImages = false;
		bool d3d12Heaps = false;
    };

	struct ExternalImageSupport {
		bool supported = false;
		bool importable = false;
		bool dedicatedOnly = false;
		uint64_t allocationSize = 0;
		uint64_t alignment = 0;
		uint32_t memoryTypeBits = 0;
	};

    Win32ExternalInteropCapabilities query_win32_external_interop(rhi::Device device) noexcept;
    Result import_d3d12_buffer(
        rhi::Device device,
        const ExternalHandle& sharedHandle,
        const rhi::ResourceDesc& desc,
        rhi::ResourcePtr& out) noexcept;
	ExternalImageSupport query_d3d12_texture_support(
		rhi::Device device,
		const rhi::ResourceDesc& desc) noexcept;
	// Whether a texture like `desc` can be placed in a D3D12 heap imported with import_d3d12_heap (not dedicated-only).
	ExternalImageSupport query_d3d12_heap_texture_support(
		rhi::Device device,
		const rhi::ResourceDesc& desc) noexcept;
	Result import_d3d12_texture(
		rhi::Device device,
		const ExternalHandle& sharedHandle,
		const rhi::ResourceDesc& desc,
		rhi::ResourcePtr& out) noexcept;
	Result import_d3d12_heap(
		rhi::Device device,
		const ExternalHandle& sharedHandle,
		const rhi::HeapDesc& desc,
		rhi::HeapPtr& out) noexcept;
    Result import_d3d12_timeline(
        rhi::Device device,
        const ExternalHandle& sharedHandle,
        uint64_t initialValue,
        const char* debugName,
        rhi::TimelinePtr& out) noexcept;

    // ---------------------------------------------------------------------------
    // Sharing with another API or process through POSIX file descriptors (OPAQUE_FD): OpenGL's GL_EXT_memory_object_fd and
    // GL_EXT_semaphore_fd import them, as another Vulkan device does. For a device created with enableExternalInterop on a
    // system other than Windows. Both sides must be on the device of one deviceUuid and driverUuid.

    struct OpaqueFdInteropCapabilities {
        bool memory = false;     // VK_KHR_external_memory_fd is enabled
        bool semaphore = false;  // VK_KHR_external_semaphore_fd is enabled, and binary semaphores export
        uint8_t deviceUuid[VK_UUID_SIZE]{};
        uint8_t driverUuid[VK_UUID_SIZE]{};
    };
    OpaqueFdInteropCapabilities query_opaque_fd_interop(rhi::Device device) noexcept;

    // What an importer must be told of a shared texture's memory. dedicated: the driver wants the allocation dedicated to
    // the image, and an importer has to import it so (GL_DEDICATED_MEMORY_OBJECT_EXT).
    struct SharedTextureMemory {
        uint64_t size = 0;
        uint64_t offset = 0;
        bool dedicated = false;
    };
    // A device-local 2D texture with memory of its own that export_shared_texture can export. Its tiling is optimal. An
    // importer recreates the image from the same size, format and usage.
    Result create_shared_texture(rhi::Device device, const rhi::ResourceDesc& desc, rhi::ResourcePtr& out, SharedTextureMemory& memory) noexcept;
    // Each call makes a new descriptor, which `out` closes. Importing one hands it to the importer: give it a duplicate,
    // or release the handle to it (MarkConsumed).
    Result export_shared_texture(rhi::Device device, rhi::Resource texture, ExternalHandle& out) noexcept;

    // Binary semaphores: GL has no import for timelines' descriptors. The caller destroys one once no submission uses it.
    Result create_shared_semaphore(rhi::Device device, const char* debugName, VkSemaphore& out) noexcept;
    Result export_shared_semaphore(rhi::Device device, VkSemaphore semaphore, ExternalHandle& out) noexcept;
    void destroy_shared_semaphore(rhi::Device device, VkSemaphore semaphore) noexcept;
    // A submission with no command lists that waits on or signals a binary semaphore. Everything submitted to the queue after
    // the wait runs after it, and the signal comes after everything submitted before it (Vulkan's submission order).
    Result queue_wait_semaphore(rhi::Queue queue, VkSemaphore semaphore) noexcept;
    Result queue_signal_semaphore(rhi::Queue queue, VkSemaphore semaphore) noexcept;

    // ---------------------------------------------------------------------------
    // Adopting a host-created device (e.g. DXVK's). BasicRHI never destroys the
    // instance/device/queues it adopts, never calls vkDeviceWaitIdle/vkQueueWaitIdle
    // on them, and brackets every vkQueueSubmit with the host's submission lock.

    // Called around every host access to an adopted VkQueue. DXVK: IDXGIVkInteropDevice
    // LockSubmissionQueue / ReleaseSubmissionQueue. Both or neither must be set.
    // On a device BasicRHI owns and shares (ShareVulkanDevice), a null queue means
    // every queue: BasicRHI holds it around vkDeviceWaitIdle. BasicRHI keeps its own calls on a queue apart itself, so there
    // the hooks may do nothing for a queue the guest never uses.
    // A thread that holds this lock may read and signal timelines. It must not call BasicRHI's queue functions, the swapchain's
    // acquire or present, or a device wait, which take BasicRHI's lock of the queue before this one, nor wait on a value whose
    // submission this lock holds back.
    struct QueueSubmissionHooks {
        void* user = nullptr;
        void (*lock)(void* user, VkQueue queue) = nullptr;
        void (*unlock)(void* user, VkQueue queue) = nullptr;
        // Optional. When set, queue submissions are handed to the host instead of calling
        // vkQueueSubmit, so it can order them within its own stream (e.g. DXVK's command
        // stream). The host must submit batches to `queue` in call order; everything the
        // submit info points at is only valid during the call. lock/unlock are then not
        // used for submissions.
        VkResult (*submit)(void* user, VkQueue queue, const VkSubmitInfo2& submitInfo) = nullptr;
    };

    struct AdoptedQueue {
        VkQueue queue = VK_NULL_HANDLE;
        uint32_t familyIndex = 0;
        uint32_t queueIndex = 0;
    };

    // The binding models BasicRHI's Vulkan backend can run on. The model is fixed for a device: an adopted device uses the one
    // whose features the host enabled (descriptorHeap; or descriptorBuffer + mutableDescriptorType; or every update-after-bind
    // feature the descriptor-sets model needs), and a host that records BasicRHI work into its own command buffers must use the
    // same model itself.
    enum BindingModelBits : uint32_t {
        BindingModel_DescriptorHeap = 1u << 0,    // VK_EXT_descriptor_heap
        BindingModel_DescriptorBuffer = 1u << 1,  // VK_EXT_descriptor_buffer + VK_EXT_mutable_descriptor_type, shaders lowered
        BindingModel_DescriptorSets = 1u << 2,    // update-after-bind descriptor sets, one binding per kind, shaders lowered per type
    };

    // What the client will create on the device, for the descriptor-buffer model's limit checks.
    struct BindingRequirements {
        // The shader-visible heap capacities the client wants (preferred) and can live with (min): a model is supported with
        // min(preferred, the device's limit) when that reaches min, and that capacity is reported per model.
        DescriptorHeapCapacities heapCapacities{};
        // What the host itself takes from the device's shared budgets (DXVK: its 2048-sampler pool and its descriptor
        // buffers), so that the two together fit.
        uint32_t hostSamplerObjects = 0;
        VkDeviceSize hostResourceDescriptorBufferBytes = 0;
        VkDeviceSize hostSamplerDescriptorBufferBytes = 0;
    };

    struct BindingModelReport {
        uint32_t supportedModels = 0;  // BindingModelBits
        // The capacities each supported model would set the device up with (0 for an unsupported model).
        uint32_t heapModelResources = 0, heapModelSamplers = 0;
        uint32_t bufferModelResources = 0, bufferModelSamplers = 0;
        uint32_t setsModelResources = 0, setsModelSamplers = 0;
        // One line per check, required against the device's value, for the log.
        std::vector<std::string> checks;
    };

    struct AdoptedVulkanDeviceInfo {
        // Optional, backend-neutral marker registration. The caller owns marker storage
        // until all submitted command buffers retire; BasicRHI only records opaque IDs.
        struct Diagnostics {
            void* user = nullptr;
            const void* (*registerMarker)(void* user, const char* name) noexcept = nullptr;
            bool detailedCommands = false;
            // BasicRHI's own crash markers in its lists, as BASICRHI_VK_CRASH_MARKERS=1 turns them on.
            bool crashMarkers = false;
        } diagnostics{};
        // The loader entry point the host used (it may be an interposer's).
        PFN_vkGetInstanceProcAddr getInstanceProcAddr = nullptr;
        VkInstance instance = VK_NULL_HANDLE;
        uint32_t instanceApiVersion = 0;
        VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
        const char* const* enabledDeviceExtensions = nullptr;
        uint32_t enabledDeviceExtensionCount = 0;
        // The instance's enabled extensions. Only VK_EXT_debug_utils is consulted: object names and
        // debugger labels are issued only when the host enabled it.
        const char* const* enabledInstanceExtensions = nullptr;
        uint32_t enabledInstanceExtensionCount = 0;
        // The pNext chain given to vkCreateDevice (VkPhysicalDeviceFeatures2 and/or
        // Vulkan 1.1-1.3 / extension feature structs). Every capability BasicRHI
        // reports is derived from it, never assumed.
        const void* enabledFeatureChain = nullptr;
        // VkDeviceCreateInfo::pEnabledFeatures, if the host used it instead of Features2.
        const VkPhysicalDeviceFeatures* enabledCoreFeatures = nullptr;
        // Indexed by rhi::QueueKind (Graphics, Compute, Copy). queues[0] is required;
        // unset kinds alias it.
        AdoptedQueue queues[3]{};
        // Queues the host created and never uses itself: Device::CreateQueue hands them out (one whose
        // family supports the kind, each once; a destroyed one is handed out again). Their families join
        // every Concurrent resource's sharing list. Submissions to them go through submissionHooks too.
        const AdoptedQueue* spareQueues = nullptr;
        uint32_t spareQueueCount = 0;
        QueueSubmissionHooks submissionHooks{};
        bool validateBarrierTransitions = false;
        // What the host passed EvaluateBindingModels for this device (heap capacities, its own sampler objects and descriptor
        // buffer bytes): adoption sets the device up the same way the evaluation said it would.
        BindingRequirements bindingRequirements{};
    };

    Result AdoptVulkanDevice(const AdoptedVulkanDeviceInfo& info, rhi::DevicePtr& out) noexcept;

    /// Shares a device from CreateVulkanDevice with a guest API that submits to its queues too (DXVK on a host-created
    /// device). From then on every queue access BasicRHI makes takes hooks.lock, submissions may be handed to hooks.submit,
    /// and whole-device waits (Device::WaitIdle, swapchain rebuilds, shutdown) wait for BasicRHI's own timelines instead of
    /// vkDeviceWaitIdle, which would need every queue externally synchronized. Call it before the first submission.
    /// It may be called again, from any thread, to replace the hooks: queue accesses that start afterwards take the new
    /// ones, and an access already inside the old lock unlocks with the old hooks. The old and new locks must therefore
    /// guard the same queues (the same guest), or the switch must happen while BasicRHI makes no queue access.
    /// @param device A device from CreateVulkanDevice.
    /// @param hooks The guest's queue lock (both lock and unlock, or neither) and optional submission hand-off.
    /// @return InvalidArgument for another device or half a lock.
    Result ShareVulkanDevice(rhi::Device device, const QueueSubmissionHooks& hooks) noexcept;

    // Which binding models a physical device supports for BasicRHI, from instance-level queries only, so that a host can ask
    // before it creates its device. BASICRHI_VK_LIMITS=base clamps every limit to the Vulkan base-spec minimum (to exercise the
    // fallbacks).
    BindingModelReport EvaluateBindingModels(PFN_vkGetInstanceProcAddr getInstanceProcAddr, VkInstance instance,
        VkPhysicalDevice physicalDevice, const BindingRequirements& requirements) noexcept;

    // The binding model a Vulkan device runs on (one BindingModelBits value), 0 for a device of another backend.
    uint32_t GetBindingModel(rhi::Device device) noexcept;

    // Whether the device binds LayoutRangeSource::PushIndex constant buffers as real uniform buffers: the descriptor-sets model
    // with push descriptors. The descriptor-heap model maps PushIndex natively, and the other cases read those constant
    // buffers from the heap. False for a device of another backend.
    bool BoundUniformBuffers(rhi::Device device) noexcept;

    // Whether the device's GPU has VK_EXT_mutable_descriptor_type and its feature, which libraries that make their own layouts can
    // need. False for a device of another backend.
    bool SupportsMutableDescriptors(rhi::Device device) noexcept;

    // Whether the device has too few graphics queues for a feature (an sl::Feature) of DeviceCreateInfo::streamlineHost. The
    // feature's queues do not exist then, so the host must not use it. False for a device of another backend.
    bool StreamlineLacksQueues(rhi::Device device, uint32_t feature) noexcept;

    /// One memory heap's budget and usage (VK_EXT_memory_budget).
    struct MemoryHeapBudget {
        uint32_t heapIndex = 0;
        VkMemoryHeapFlags flags = 0;
        uint64_t heapSize = 0;
        // VK_EXT_memory_budget was enabled: budget and usage are the driver's. Without it the budget is the heap's size and
        // the usage is 0.
        bool hasBudget = false;
        uint64_t budget = 0;  // heapBudget: what the process can use before the OS starts demoting its memory
        uint64_t usage = 0;   // heapUsage: what the whole process uses, not BasicRHI alone
        // The usage reached the budget. AMD's Windows driver clamps heapUsage to heapBudget, so the real usage can be
        // higher: do not derive memory outside your own allocations as usage minus them while this is set.
        bool usageAtBudget = false;
    };

    /// Queries the budget and usage of every memory heap of a Vulkan device.
    /// @param device A device from CreateVulkanDevice or AdoptVulkanDevice.
    /// @param out Receives up to capacity heaps, in heap order. May be null when capacity is 0.
    /// @param capacity The number of entries out holds.
    /// @return The device's heap count (0 for a device of another backend); fewer than that are written when capacity is smaller.
    uint32_t QueryMemoryHeapBudgets(rhi::Device device, MemoryHeapBudget* out, uint32_t capacity) noexcept;

    /// The native crash-diagnostic sources a device runs with (DeviceCreateInfo::enableCrashMarkers).
    struct CrashDiagnosticsState {
        bool deviceFault = false;    // VK_EXT_device_fault: queried on device loss
        bool bufferMarkers = false;  // VK_AMD_buffer_marker: the last marker begun and finished per command list
        bool checkpoints = false;    // VK_NV_device_diagnostic_checkpoints: the last checkpoints per queue
    };

    /// Which native crash-diagnostic sources a Vulkan device runs with. All false when they are off, and for an adopted
    /// device (its host's checkpoint callbacks are used instead).
    CrashDiagnosticsState GetCrashDiagnostics(rhi::Device device) noexcept;

    /// Logs the native crash markers: per command list the last marker the GPU began and the last it finished, and per
    /// queue the last checkpoints. BasicRHI does this by itself when it sees VK_ERROR_DEVICE_LOST; a host that sees the
    /// loss first calls it.
    /// @param device A device from CreateVulkanDevice.
    /// @param deviceLost Also query and log VK_EXT_device_fault's report (only meaningful once the device is lost).
    /// @return The number of marker lines logged; 0 when crash markers are off.
    uint32_t DumpCrashDiagnostics(rhi::Device device, bool deviceLost) noexcept;

    /// Driver calls made so far, every Vulkan device together. The difference over a window shows what ran in it: a
    /// graph teardown on one thread against the command buffer resets on the others, say.
    struct DriverCallCounts {
        uint64_t commandBufferResets = 0;
        uint64_t commandBuffersFreed = 0;
        uint64_t commandPoolsDestroyed = 0;
        uint64_t pipelinesDestroyed = 0;
        uint64_t queryPoolsDestroyed = 0;
        uint64_t descriptorPoolsDestroyed = 0;
        uint64_t semaphoresDestroyed = 0;
        uint64_t resourcesDestroyed = 0;  // buffers and images
        uint64_t memoryFreed = 0;
    };
    DriverCallCounts GetDriverCallCounts() noexcept;

    // Non-owning import of a host image. currentLayout is the layout the image is in
    // when BasicRHI first uses it; the host keeps ownership of image and memory.
    struct ImportedImageDesc {
        VkImage image = VK_NULL_HANDLE;
        VkImageCreateInfo createInfo{ VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        VkImageLayout currentLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        // The host keeps the image in VK_IMAGE_LAYOUT_GENERAL and may use it between BasicRHI's commands
        // (D3D12's simultaneous-access contract): BasicRHI never moves it out of GENERAL, and its views
        // and attachments are used in GENERAL. Requires currentLayout GENERAL; pair with barriers whose
        // layouts are Common (ORG: ExternalTextureResource with commonLayoutOnly).
        bool simultaneousAccess = false;
        const char* debugName = nullptr;
    };
    Result import_image(rhi::Device device, const ImportedImageDesc& desc, rhi::ResourcePtr& out) noexcept;

    // Non-owning import of a whole host buffer. Bindless descriptors need
    // VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT in usage.
    struct ImportedBufferDesc {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        VkBufferUsageFlags usage = 0;
        bool concurrentSharing = false;
        const char* debugName = nullptr;
    };
    Result import_buffer(rhi::Device device, const ImportedBufferDesc& desc, rhi::ResourcePtr& out) noexcept;

    // A check of a buffer view ref (rhi_shader_abi.h), for diagnostics: what its slot names, what the pair's descriptors were
    // written with, and whether the heap holds those bytes. Takes the views mutex: not for hot paths.
    struct BufferViewRefCheck {
        bool heapSet = false;            // a pair heap is set (Device::SetBufferViewRefSlots)
        bool isPair = false;             // the slot is a pair's first slot, live or released
        bool pairLive = false;           // a buffer holds the pair
        uint64_t pairKey = 0;            // that buffer's handle (generation << 32 | index), or the last one's
        uint64_t descriptorAddress = 0;  // what the pair's descriptors were written with (the last buffer's when released)
        uint64_t descriptorRange = 0;
        bool resourceGiven = false;      // a resource handle was passed
        bool resourceLive = false;       // it is a live buffer
        bool pairIsResource = false;     // the pair is that buffer's
        uint64_t resourceAddress = 0;    // its device address now
        uint64_t resourceSize = 0;       // its size
        bool heapChecked = false;        // the heap's bytes could be read (not in the descriptor-sets model)
        bool heapMismatched = false;     // the heap's bytes for the pair differ from what was written
        bool slotZeroNonzero = false;    // the heap's slot 0 is not zeros (a load through a null ref reads it)
    };
    bool check_buffer_view_ref(rhi::Device device, uint32_t viewSlot, rhi::ResourceHandle resource, BufferViewRefCheck& out) noexcept;

    // The device address of a host buffer (vkGetBufferDeviceAddress), for diagnostics; 0 without one. The buffer must be alive and
    // have VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT.
    uint64_t get_vk_buffer_device_address(rhi::Device device, VkBuffer buffer) noexcept;

    // Non-owning wrap of a VkCommandBuffer recorded by the host (an adopted device's), already begun: every recording call
    // works on it, starting with nothing bound (no heaps, layout, pipeline or pass), and records on one thread at a time. End
    // and Recycle are no-ops (End closes only a pass this wrapper began), the RHI never submits it, and destroying the
    // wrapper leaves the VkCommandBuffer alone. Barriers recorded through it are not reflected in BasicRHI's resource layout
    // tracking. GPU scratch its recording allocates - generated-commands preprocess memory, emulated root constants, transient
    // query pools - lives with the wrapper: keep it until the host's submission of the buffer completes if any was used.
    CommandListPtr AdoptCommandBuffer(Device& device, VkCommandBuffer commandBuffer, QueueKind kind) noexcept;

    // The host destroyed an adopted VkDevice before BasicRHI was shut down: release
    // BasicRHI's bookkeeping without touching any Vulkan handle.
    void abandon_device(rhi::Device device) noexcept;

    inline bool spirv_instruction_string_equals(const uint32_t* words, uint32_t wordCount, const char* expected) noexcept {
        const char* bytes = reinterpret_cast<const char*>(words);
        const size_t byteCount = static_cast<size_t>(wordCount) * sizeof(uint32_t);
        const size_t expectedLength = std::strlen(expected);
        return expectedLength < byteCount && std::memcmp(bytes, expected, expectedLength) == 0 && bytes[expectedLength] == '\0';
    }

    // FidelityFX FSR3's upscaling shader has typos that annoy the Vulkan validation layers
    inline bool patch_fsr3_luma_history_image_format(std::vector<uint32_t>& spirvWords) {
        constexpr uint16_t OpName = 5;
        constexpr uint16_t OpTypeImage = 25;
        constexpr uint16_t OpTypePointer = 32;
        constexpr uint16_t OpVariable = 59;
        constexpr uint32_t SpvImageFormatRgba16f = 2;
        constexpr uint32_t SpvImageFormatRgba8 = 4;

        uint32_t lumaHistoryVariableId = 0;
        uint32_t lumaHistoryPointerTypeId = 0;
        uint32_t lumaHistoryImageTypeId = 0;

        for (size_t offset = 5; offset < spirvWords.size();) {
            const uint32_t instruction = spirvWords[offset];
            const uint16_t wordCount = static_cast<uint16_t>(instruction >> 16);
            const uint16_t opcode = static_cast<uint16_t>(instruction & 0xffffu);
            if (wordCount == 0 || offset + wordCount > spirvWords.size()) {
                return false;
            }

            if (opcode == OpName && wordCount >= 3 && spirv_instruction_string_equals(&spirvWords[offset + 2], wordCount - 2, "rw_luma_history")) {
                lumaHistoryVariableId = spirvWords[offset + 1];
                break;
            }

            offset += wordCount;
        }

        if (lumaHistoryVariableId == 0) {
            return false;
        }

        for (size_t offset = 5; offset < spirvWords.size();) {
            const uint32_t instruction = spirvWords[offset];
            const uint16_t wordCount = static_cast<uint16_t>(instruction >> 16);
            const uint16_t opcode = static_cast<uint16_t>(instruction & 0xffffu);
            if (wordCount == 0 || offset + wordCount > spirvWords.size()) {
                return false;
            }

            if (opcode == OpVariable && wordCount >= 4 && spirvWords[offset + 2] == lumaHistoryVariableId) {
                lumaHistoryPointerTypeId = spirvWords[offset + 1];
                break;
            }

            offset += wordCount;
        }

        if (lumaHistoryPointerTypeId == 0) {
            return false;
        }

        for (size_t offset = 5; offset < spirvWords.size();) {
            const uint32_t instruction = spirvWords[offset];
            const uint16_t wordCount = static_cast<uint16_t>(instruction >> 16);
            const uint16_t opcode = static_cast<uint16_t>(instruction & 0xffffu);
            if (wordCount == 0 || offset + wordCount > spirvWords.size()) {
                return false;
            }

            if (opcode == OpTypePointer && wordCount >= 4 && spirvWords[offset + 1] == lumaHistoryPointerTypeId) {
                lumaHistoryImageTypeId = spirvWords[offset + 3];
                break;
            }

            offset += wordCount;
        }

        if (lumaHistoryImageTypeId == 0) {
            return false;
        }

        for (size_t offset = 5; offset < spirvWords.size();) {
            const uint32_t instruction = spirvWords[offset];
            const uint16_t wordCount = static_cast<uint16_t>(instruction >> 16);
            const uint16_t opcode = static_cast<uint16_t>(instruction & 0xffffu);
            if (wordCount == 0 || offset + wordCount > spirvWords.size()) {
                return false;
            }

            if (opcode == OpTypeImage && wordCount >= 9 && spirvWords[offset + 1] == lumaHistoryImageTypeId && spirvWords[offset + 8] == SpvImageFormatRgba8) {
                spirvWords[offset + 8] = SpvImageFormatRgba16f;
                return true;
            }

            offset += wordCount;
        }

        return false;
    }

    inline VkResult VKAPI_CALL create_shader_module_with_fsr3_luma_history_format_fix(
        VkDevice device,
        const VkShaderModuleCreateInfo* createInfo,
        const VkAllocationCallbacks* allocator,
        VkShaderModule* shaderModule) {
        if (createInfo && createInfo->pCode && createInfo->codeSize >= 5u * sizeof(uint32_t) && createInfo->codeSize % sizeof(uint32_t) == 0u) {
            VkShaderModuleCreateInfo patchedCreateInfo = *createInfo;
            std::vector<uint32_t> patchedWords(createInfo->pCode, createInfo->pCode + createInfo->codeSize / sizeof(uint32_t));
            if (patch_fsr3_luma_history_image_format(patchedWords)) {
                patchedCreateInfo.pCode = patchedWords.data();
                return vkCreateShaderModule(device, &patchedCreateInfo, allocator, shaderModule);
            }
        }

        return vkCreateShaderModule(device, createInfo, allocator, shaderModule);
    }

    // Patch for drivers that don't support storage buffers in descriptor pools without an explicit storage buffer descriptor
    inline VkResult VKAPI_CALL create_descriptor_pool_with_storage_buffer_fallback(
        VkDevice device,
        const VkDescriptorPoolCreateInfo* createInfo,
        const VkAllocationCallbacks* allocator,
        VkDescriptorPool* descriptorPool) noexcept {
        if (createInfo && createInfo->pPoolSizes && createInfo->poolSizeCount > 0u) {
            bool hasStorageBuffer = false;
            uint32_t storageBufferDescriptorCount = 0;
            for (uint32_t index = 0; index < createInfo->poolSizeCount; ++index) {
                const VkDescriptorPoolSize& poolSize = createInfo->pPoolSizes[index];
                hasStorageBuffer = hasStorageBuffer || poolSize.type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                if (poolSize.descriptorCount > storageBufferDescriptorCount) {
                    storageBufferDescriptorCount = poolSize.descriptorCount;
                }
            }

            if (!hasStorageBuffer && createInfo->poolSizeCount < 16u && storageBufferDescriptorCount > 0u) {
                VkDescriptorPoolSize poolSizes[16]{};
                for (uint32_t index = 0; index < createInfo->poolSizeCount; ++index) {
                    poolSizes[index] = createInfo->pPoolSizes[index];
                }
                poolSizes[createInfo->poolSizeCount] = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, storageBufferDescriptorCount };

                VkDescriptorPoolCreateInfo patchedCreateInfo = *createInfo;
                patchedCreateInfo.poolSizeCount = createInfo->poolSizeCount + 1u;
                patchedCreateInfo.pPoolSizes = poolSizes;
                return vkCreateDescriptorPool(device, &patchedCreateInfo, allocator, descriptorPool);
            }
        }

        return vkCreateDescriptorPool(device, createInfo, allocator, descriptorPool);
    }

    template <typename THandle>
    inline THandle from_native_void(void* ptr) noexcept {
        if constexpr (std::is_pointer_v<THandle>) {
            return static_cast<THandle>(ptr);
        }
        else {
            return static_cast<THandle>(reinterpret_cast<uintptr_t>(ptr));
        }
    }

    inline VkInstance get_instance(rhi::Device device) {
        VulkanDeviceInfo info{};
        if (!QueryNativeDevice(device, RHI_IID_VK_DEVICE, &info, sizeof(info))) return VK_NULL_HANDLE;
        return from_native_void<VkInstance>(info.instance);
    }

    inline VkPhysicalDevice get_physical_device(rhi::Device device) {
        VulkanDeviceInfo info{};
        if (!QueryNativeDevice(device, RHI_IID_VK_DEVICE, &info, sizeof(info))) return VK_NULL_HANDLE;
		return from_native_void<VkPhysicalDevice>(info.physicalDevice);
    }

    uint64_t get_adapter_luid(rhi::Device device) noexcept;

    inline VkDevice get_device(rhi::Device device) {
        VulkanDeviceInfo info{};
        if (!QueryNativeDevice(device, RHI_IID_VK_DEVICE, &info, sizeof(info))) return VK_NULL_HANDLE;
		return from_native_void<VkDevice>(info.device);
    }

    // FidelityFX internally tries to use KHR variants of certain functions, but they may not be exported by all VK1.1+ loaders
    // If that happens, FFX will crash in CreateContext, so we must wrap the device proc addr to return core versions of those functions when the KHR variants are not found
    inline PFN_vkVoidFunction VKAPI_CALL get_device_proc_addr_with_core_alias_fallback(VkDevice device, const char* name) noexcept {
        PFN_vkVoidFunction proc = vkGetDeviceProcAddr(device, name);
        if (name && std::strcmp(name, "vkCreateDescriptorPool") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&create_descriptor_pool_with_storage_buffer_fallback);
        }
        if (name && std::strcmp(name, "vkCreateShaderModule") == 0) {
            return reinterpret_cast<PFN_vkVoidFunction>(&create_shader_module_with_fsr3_luma_history_format_fix);
        }
        if (!proc && name) {
#if defined(VK_VERSION_1_1)
            if (std::strcmp(name, "vkGetBufferMemoryRequirements2KHR") == 0) {
                proc = vkGetDeviceProcAddr(device, "vkGetBufferMemoryRequirements2");
            }
            else if (std::strcmp(name, "vkGetImageMemoryRequirements2KHR") == 0) {
                proc = vkGetDeviceProcAddr(device, "vkGetImageMemoryRequirements2");
            }
#endif
        }
        return proc;
    }

    inline PFN_vkGetDeviceProcAddr get_device_proc_addr() noexcept {
        return get_device_proc_addr_with_core_alias_fallback;
    }

    inline uint32_t get_api_version(rhi::Device device) {
        VulkanDeviceInfo info{};
        if (!QueryNativeDevice(device, RHI_IID_VK_DEVICE, &info, sizeof(info))) return VK_API_VERSION_1_0;
        return info.apiVersion ? info.apiVersion : VK_API_VERSION_1_0;
    }

    inline uint32_t get_device_api_version(rhi::Device device) {
        VulkanDeviceInfo info{};
        if (!QueryNativeDevice(device, RHI_IID_VK_DEVICE, &info, sizeof(info))) return VK_API_VERSION_1_0;
        return info.deviceApiVersion ? info.deviceApiVersion : VK_API_VERSION_1_0;
    }

    inline VkQueue get_queue(rhi::Queue queue) {
        VulkanQueueInfo info{};
        if (!QueryNativeQueue(queue, RHI_IID_VK_QUEUE, &info, sizeof(info))) return VK_NULL_HANDLE;
		return from_native_void<VkQueue>(info.queue);
    }

    inline uint32_t get_queue_family_index(rhi::Queue queue) {
        VulkanQueueInfo info{};
        if (!QueryNativeQueue(queue, RHI_IID_VK_QUEUE, &info, sizeof(info))) return 0u;
        return info.familyIndex;
    }

    inline VkCommandBuffer get_cmd_list(rhi::CommandList commandList) {
        VulkanCmdBufInfo info{};
        if (!QueryNativeCmdList(commandList, RHI_IID_VK_COMMAND_BUFFER, &info, sizeof(info))) return VK_NULL_HANDLE;
		return from_native_void<VkCommandBuffer>(info.commandBuffer);
    }

    inline VkSwapchainKHR get_swapchain(rhi::Swapchain swapchain) {
        VulkanSwapchainInfo info{};
        if (!QueryNativeSwapchain(swapchain, RHI_IID_VK_SWAPCHAIN, &info, sizeof(info))) return VK_NULL_HANDLE;
		return from_native_void<VkSwapchainKHR>(info.swapchain);
    }

    inline VkImage get_resource(rhi::Resource resource) {
        VulkanResourceInfo info{};
        if (!QueryNativeResource(resource, RHI_IID_VK_RESOURCE, &info, sizeof(info))) return VK_NULL_HANDLE;
        return from_native_void<VkImage>(info.resource);
    }

    inline bool get_resource_info(rhi::Resource resource, VulkanResourceInfo& info) {
        info = {};
        return QueryNativeResource(resource, RHI_IID_VK_RESOURCE, &info, sizeof(info));
    }

    inline bool get_descriptor_slot_info(rhi::Device device, rhi::DescriptorSlot slot, VulkanDescriptorSlotInfo& info) {
        info = {};
        return QueryNativeDescriptorSlot(device, slot, RHI_IID_VK_DESCRIPTOR_SLOT, &info, sizeof(info));
    }

    inline VkImageView get_image_view(rhi::Device device, rhi::DescriptorSlot slot) {
        VulkanDescriptorSlotInfo info{};
        if (!get_descriptor_slot_info(device, slot, info)) return VK_NULL_HANDLE;
        return from_native_void<VkImageView>(info.imageView);
    }

    inline uint64_t get_buffer_device_address(rhi::Resource resource) {
        VulkanResourceInfo info{};
        if (!QueryNativeResource(resource, RHI_IID_VK_RESOURCE, &info, sizeof(info))) return 0u;
        return info.deviceAddress;
    }
} // namespace rhi::vulkan

#else

#define BASICRHI_HAS_VULKAN_HEADERS 0

#endif
