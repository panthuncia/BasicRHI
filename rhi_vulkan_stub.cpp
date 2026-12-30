// What the Vulkan backend's callers link when BasicRHI is built without it (BASICRHI_ENABLE_VULKAN off): no device can be made, and
// code that handles both backends finds that nothing is supported. Without the Vulkan headers rhi_interop_vulkan.h declares none of
// the interop functions, so there is nothing to define either.
#include "rhi.h"
#include "rhi_interop_vulkan.h"

namespace rhi {
    Result CreateVulkanDevice(const DeviceCreateInfo&, DevicePtr& out, bool) noexcept {
        out.Reset();
        return Result::Unsupported;
    }
}

#ifdef BASICRHI_HAS_VULKAN_HEADERS
namespace rhi::vulkan {
    Win32ExternalInteropCapabilities query_win32_external_interop(rhi::Device) noexcept { return {}; }

    ExternalImageSupport query_d3d12_texture_support(rhi::Device, const rhi::ResourceDesc&) noexcept { return {}; }

    ExternalImageSupport query_d3d12_heap_texture_support(rhi::Device, const rhi::ResourceDesc&) noexcept { return {}; }

    Result import_d3d12_buffer(rhi::Device, const ExternalHandle&, const rhi::ResourceDesc&, rhi::ResourcePtr& out) noexcept {
        out.Reset();
        return Result::Unsupported;
    }

    Result import_d3d12_texture(rhi::Device, const ExternalHandle&, const rhi::ResourceDesc&, rhi::ResourcePtr& out) noexcept {
        out.Reset();
        return Result::Unsupported;
    }

    Result import_d3d12_heap(rhi::Device, const ExternalHandle&, const rhi::HeapDesc&, rhi::HeapPtr& out) noexcept {
        out.Reset();
        return Result::Unsupported;
    }

    Result import_d3d12_timeline(rhi::Device, const ExternalHandle&, uint64_t, const char*, rhi::TimelinePtr& out) noexcept {
        out.Reset();
        return Result::Unsupported;
    }

    bool BoundUniformBuffers(rhi::Device) noexcept { return false; }

    bool SupportsMutableDescriptors(rhi::Device) noexcept { return false; }

    bool StreamlineLacksQueues(rhi::Device, uint32_t) noexcept { return false; }

    DriverCallCounts GetDriverCallCounts() noexcept { return {}; }
}
#endif
