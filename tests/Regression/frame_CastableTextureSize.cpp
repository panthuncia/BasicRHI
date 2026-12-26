// The size of a block-compressed texture that a compute pass writes through an uncompressed view (BC7 with a castable
// R32G32B32A32_UINT). D3D12 sizes it only with its castable formats. The size a query gives must be the size the backend accounts for
// the texture it creates, committed and placed, and nothing on the way may ask without the formats (debug layer message 599).
// A query that fails must be a failure with the size UINT64_MAX, on both backends: a caller that rounds a size up would wrap it.
// Returns 0: passed, 1: the bug, 2: a control or the setup failed, 77: no device, or no relaxed format casting.
#include "rhi.h"
#include "rhi_feature_info.h"
#include "rhi_interop_dx12.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {
	const rhi::Format kBlockView[] = { rhi::Format::R32G32B32A32_UInt };

	rhi::ResourceDesc Texture(const char* name, bool written) {
		rhi::ResourceDesc desc{};
		desc.type = rhi::ResourceType::Texture2D;
		desc.contentLifetime = rhi::ContentLifetime::Persistent;
		desc.debugName = name;
		desc.texture.format = rhi::Format::BC7_UNorm;
		desc.texture.width = 1024;
		desc.texture.height = 1024;
		desc.texture.depthOrLayers = 2;
		desc.texture.mipLevels = 1;
		desc.texture.sampleCount = 1;
		desc.texture.initialLayout = rhi::ResourceLayout::Common;
		if (written) {
			desc.resourceFlags |= rhi::ResourceFlags::RF_AllowUnorderedAccess;
			desc.castableFormats = rhi::Span<rhi::Format>(kBlockView);
		}
		return desc;
	}

	// How often the debug layer reported message 599 (CREATERESOURCE_INVALIDMISCFLAGS).
	size_t RefusedDescriptions(ID3D12Device* device) {
		ID3D12InfoQueue* queue = nullptr;
		if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&queue)))) return 0;
		size_t found = 0;
		const UINT64 count = queue->GetNumStoredMessagesAllowedByRetrievalFilter();
		for (UINT64 i = 0; i < count; ++i) {
			SIZE_T bytes = 0;
			if (FAILED(queue->GetMessage(i, nullptr, &bytes)) || bytes == 0) continue;
			std::vector<std::byte> storage(bytes);
			auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
			if (SUCCEEDED(queue->GetMessage(i, message, &bytes)) && static_cast<int>(message->ID) == 599) ++found;
		}
		queue->Release();
		return found;
	}

	// The bytes the backend's list of live resources gives a texture. UINT64_MAX - 1: not in the list.
	uint64_t AccountedBytes(rhi::Device& device, const char* name) {
		const std::string path = (std::filesystem::temp_directory_path() / "basicrhi_castable_texture_size.csv").string();
		uint64_t bytes = UINT64_MAX - 1;
		if (rhi::IsOk(device.WriteLiveMemoryCsv(path.c_str()))) {
			std::ifstream file(path + ".resources.csv");
			for (std::string line; std::getline(file, line);)
				if (line.size() > std::strlen(name) && line.ends_with(name)) bytes = std::strtoull(line.c_str(), nullptr, 10);
		}
		std::error_code ignored;
		std::filesystem::remove(path, ignored);
		std::filesystem::remove(path + ".resources.csv", ignored);
		return bytes;
	}

	int CheckSizes(rhi::Device device) {
		struct Case { const char* what; const char* committed; const char* placed; bool written; };
		const Case cases[] = {
			{ "CONTROL a BC7 texture that is only sampled", "plain committed", "plain placed", false },
			{ "a BC7 texture written through a uint view", "written committed", "written placed", true },
		};
		ID3D12Device* native = rhi::dx12::get_device(device);
		int result = 0;
		for (const Case& test : cases) {
			const size_t refusedBefore = RefusedDescriptions(native);
			const auto committedDesc = Texture(test.committed, test.written);
			const auto placedDesc = Texture(test.placed, test.written);
			rhi::ResourceAllocationInfo info{};
			const rhi::Result asked = device.GetResourceAllocationInfo(&placedDesc, 1, &info);
			rhi::ResourcePtr committed, placed;
			rhi::HeapPtr heap;
			bool made = rhi::IsOk(asked) && info.sizeInBytes >= 2ull * 1024 * 1024 && info.sizeInBytes < 64ull * 1024 * 1024;
			made = made && rhi::IsOk(device.CreateCommittedResource(committedDesc, committed));
			made = made && rhi::IsOk(device.CreateHeap({ .sizeBytes = info.sizeInBytes, .memory = rhi::HeapType::DeviceLocal,
				.flags = rhi::HeapFlags::DenyBuffers | rhi::HeapFlags::DenyRtDsTextures, .debugName = "castable texture heap" }, heap));
			made = made && rhi::IsOk(device.CreatePlacedResource(heap->GetHandle(), 0, placedDesc, placed));
			if (!made) {
				std::printf("%s %s: expected a size and both textures, got %s, %llu bytes\n", test.written ? "BUG" : "CONTROL FAILED", test.what,
					rhi::ResultName(asked), static_cast<unsigned long long>(info.sizeInBytes));
				return test.written ? 1 : 2;
			}
			const uint64_t committedBytes = AccountedBytes(device, test.committed);
			const uint64_t placedBytes = AccountedBytes(device, test.placed);
			const size_t refused = RefusedDescriptions(native) - refusedBefore;
			if (committedBytes == info.sizeInBytes && placedBytes == info.sizeInBytes && refused == 0) {
				std::printf("%s ok: %llu bytes\n", test.what, static_cast<unsigned long long>(info.sizeInBytes));
				continue;
			}
			std::printf("%s %s: expected %llu bytes for both and no refused description, got committed %llu, placed %llu, %zu refused\n",
				test.written ? "BUG" : "CONTROL FAILED", test.what, static_cast<unsigned long long>(info.sizeInBytes),
				static_cast<unsigned long long>(committedBytes), static_cast<unsigned long long>(placedBytes), refused);
			if (!test.written) return 2;
			result = 1;
		}
		return result;
	}

	int CheckFailedQueries(rhi::Device device, const char* backend) {
		auto good = Texture("good", false);
		auto noFormat = good;
		noFormat.texture.format = rhi::Format::Unknown;
		rhi::ResourceAllocationInfo info{};
		if (rhi::Failed(device.GetResourceAllocationInfo(&good, 1, &info)) || info.sizeInBytes == 0 || info.sizeInBytes == UINT64_MAX) {
			std::printf("CONTROL FAILED %s: no size for a plain texture\n", backend);
			return 2;
		}
		const rhi::ResourceDesc set[] = { good, noFormat };
		rhi::ResourceAllocationInfo infos[2]{};
		const rhi::Result asked = device.GetResourceAllocationInfo(set, 2, infos);
		if (!rhi::Failed(asked) || infos[0].sizeInBytes != UINT64_MAX || infos[1].sizeInBytes != UINT64_MAX) {
			std::printf("BUG %s: expected a failure and the sizes UINT64_MAX for a texture without a format, got %s, %llu and %llu\n", backend,
				rhi::ResultName(asked), static_cast<unsigned long long>(infos[0].sizeInBytes), static_cast<unsigned long long>(infos[1].sizeInBytes));
			return 1;
		}
		std::printf("%s: a failed query is a failure\n", backend);
		return 0;
	}
}

int main() {
	rhi::DeviceCreateInfo createInfo{};
	createInfo.backend = rhi::Backend::D3D12;
	createInfo.enableDebug = true;
	rhi::DevicePtr d3d12;
	if (rhi::Failed(rhi::CreateD3D12Device(createInfo, d3d12))) {
		std::printf("SKIPPED no D3D12 device\n");
		return 77;
	}
	EnhancedBarriersFeatureInfo features{};
	const bool casts = rhi::IsOk(d3d12->QueryFeatureInfo(&features.header)) && features.relaxedFormatCasting;
	int result = casts ? CheckSizes(d3d12.Get()) : 77;
	if (!casts) std::printf("SKIPPED the device has no relaxed format casting\n");
	if (result == 2) return 2;
	const auto merge = [&](int part) { if (part == 2 || (part == 1 && result != 2)) result = part; };
	merge(CheckFailedQueries(d3d12.Get(), "D3D12"));

	createInfo.backend = rhi::Backend::Vulkan;
	createInfo.enableDebug = false;
	rhi::DevicePtr vulkan;
	if (rhi::IsOk(rhi::CreateVulkanDevice(createInfo, vulkan))) merge(CheckFailedQueries(vulkan.Get(), "Vulkan"));
	else std::printf("no Vulkan device: that half is not checked\n");
	return result;
}
