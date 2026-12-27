// What BasicRHI asks the Vulkan driver for when it makes images and image views, seen by standing in for the driver's functions.
//   F3: a shader resource view of one slice of a multisampled array texture (SrvDim::Texture2DMSArray). SrvDesc is a union, and
//       tex2DMSArray.firstArraySlice lies where tex2DArray.mostDetailedMip does: the view's first mip becomes the slice number.
//       Expected value: mip 0 (a multisampled image has one mip, VUID-VkImageCreateInfo-samples-02257) and the slice asked for, as the D3D12
//       backend gives. The wrong range never reaches the driver: the stand-ins set it right on the way.
// Nothing is submitted. Argument: F3. Exit codes: 0 pass, 1 the bug is there, 2 a control or the setup failed, 77 no Vulkan device
#include "rhi.h"
#include "rhi_helpers.h"
#include "rhi_interop_vulkan.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
	constexpr int kPass = 0;
	constexpr int kBug = 1;
	constexpr int kBroken = 2;
	constexpr int kSkip = 77;

	int Broken(const char* what) {
		std::printf("CONTROL failed: %s\n", what);
		return kBroken;
	}

	struct Trace {
		static inline PFN_vkCreateImage createImage = nullptr;
		static inline PFN_vkCreateBuffer createBuffer = nullptr;
		static inline PFN_vkCreateImageView createImageView = nullptr;
		static inline PFN_vkWriteResourceDescriptorsEXT writeDescriptors = nullptr;
		static inline uint32_t images = 0, buffers = 0, views = 0;
		static inline VkImageCreateFlags imageFlags = 0;
		static inline VkBufferCreateFlags bufferFlags = 0;
		static inline VkImageSubresourceRange range{};

		static VKAPI_ATTR VkResult VKAPI_CALL CreateImage(VkDevice device, const VkImageCreateInfo* info, const VkAllocationCallbacks* allocator, VkImage* image) {
			++images;
			imageFlags = info->flags;
			return createImage(device, info, allocator, image);
		}
		static VKAPI_ATTR VkResult VKAPI_CALL CreateBuffer(VkDevice device, const VkBufferCreateInfo* info, const VkAllocationCallbacks* allocator, VkBuffer* buffer) {
			++buffers;
			bufferFlags = info->flags;
			return createBuffer(device, info, allocator, buffer);
		}
		static VkImageViewCreateInfo Noted(const VkImageViewCreateInfo& info) {
			++views;
			range = info.subresourceRange;
			VkImageViewCreateInfo safe = info;
			safe.subresourceRange.baseMipLevel = 0;
			return safe;
		}
		static VKAPI_ATTR VkResult VKAPI_CALL CreateImageView(VkDevice device, const VkImageViewCreateInfo* info, const VkAllocationCallbacks* allocator, VkImageView* view) {
			const VkImageViewCreateInfo safe = Noted(*info);
			return createImageView(device, &safe, allocator, view);
		}
		// The descriptor heap model writes an image descriptor from the view's create info.
		static VKAPI_ATTR VkResult VKAPI_CALL WriteDescriptors(VkDevice device, uint32_t count, const VkResourceDescriptorInfoEXT* infos, const VkHostAddressRangeEXT* ranges) {
			if (count != 1 || infos->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || !infos->data.pImage || !infos->data.pImage->pView)
				return writeDescriptors(device, count, infos, ranges);
			const VkImageViewCreateInfo safe = Noted(*infos->data.pImage->pView);
			VkImageDescriptorInfoEXT image = *infos->data.pImage;
			image.pView = &safe;
			VkResourceDescriptorInfoEXT info = *infos;
			info.data.pImage = &image;
			return writeDescriptors(device, 1, &info, ranges);
		}

		Trace() {
			createImage = vkCreateImage;
			createBuffer = vkCreateBuffer;
			createImageView = vkCreateImageView;
			writeDescriptors = vkWriteResourceDescriptorsEXT;
			vkCreateImage = &CreateImage;
			vkCreateBuffer = &CreateBuffer;
			vkCreateImageView = &CreateImageView;
			if (writeDescriptors) vkWriteResourceDescriptorsEXT = &WriteDescriptors;
		}
		~Trace() {
			vkCreateImage = createImage;
			vkCreateBuffer = createBuffer;
			vkCreateImageView = createImageView;
			vkWriteResourceDescriptorsEXT = writeDescriptors;
		}
	};

	int MultisampledArrayView(rhi::Device device) {
		rhi::ResourcePtr texture;
		if (rhi::Failed(device.CreateCommittedResource(rhi::helpers::ResourceDesc::Tex2D(rhi::ContentLifetime::Transient, rhi::Format::R8G8B8A8_UNorm,
				rhi::HeapType::DeviceLocal, 64, 64, 1, 4, 2, rhi::ResourceLayout::Undefined, nullptr, rhi::RF_AllowRenderTarget, "Multisampled array"), texture)))
			return Broken("the multisampled array texture");
		rhi::DescriptorHeapPtr heap;
		if (rhi::Failed(device.CreateDescriptorHeap({ rhi::DescriptorHeapType::CbvSrvUav, 16, true, "Multisampled array views" }, heap)))
			return Broken("the descriptor heap");

		const Trace trace;
		const auto view = [&](uint32_t slice) {
			rhi::SrvDesc desc{};
			desc.dimension = rhi::SrvDim::Texture2DMSArray;
			desc.tex2DMSArray.firstArraySlice = slice;
			desc.tex2DMSArray.arraySize = 1;
			Trace::views = 0;
			return rhi::IsOk(device.CreateShaderResourceView(rhi::DescriptorSlot(heap->GetHandle(), slice), texture->GetHandle(), desc)) && Trace::views != 0;
		};
		if (!view(0)) return Broken("the view of slice 0");
		if (Trace::range.baseMipLevel != 0 || Trace::range.levelCount != 1 || Trace::range.baseArrayLayer != 0 || Trace::range.layerCount != 1)
			return Broken("the view of slice 0 names mip 0 and layer 0");
		std::printf("CONTROL ok\n");
		if (!view(1)) return Broken("the view of slice 1");
		if (Trace::range.baseMipLevel != 0 || Trace::range.levelCount != 1 || Trace::range.baseArrayLayer != 1 || Trace::range.layerCount != 1) {
			std::printf("BUG F3: expected the view of slice 1 to name mip 0 and layer 1, got mip %u and layer %u of an image with one mip\n",
				Trace::range.baseMipLevel, Trace::range.baseArrayLayer);
			return kBug;
		}
		return kPass;
	}

}

int main(int argc, char** argv) {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	rhi::DeviceCreateInfo createInfo{};
	createInfo.backend = rhi::Backend::Vulkan;
	rhi::DevicePtr device;
	if (const rhi::Result created = rhi::CreateVulkanDevice(createInfo, device); rhi::Failed(created)) {
		std::printf("no Vulkan device (%s), skipped\n", rhi::ResultName(created));
		return kSkip;
	}
	if (argc > 1 && std::strcmp(argv[1], "F3") == 0) return MultisampledArrayView(device.Get());
	return Broken("argument F3");
}
