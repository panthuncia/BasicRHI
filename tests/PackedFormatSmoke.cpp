// The packed colour formats (B5G6R5, B5G5R5A1, B4G4R4A4, R9G9B9E5) as a shader reads them on Vulkan: one texel of each, its bits
// laid out as DXGI and DDS files have them and no two channels alike, drawn into a column of an R8G8B8A8 target and read back.
#include "rhi.h"
#include "rhi_helpers.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace {
	struct Case {
		const char* name;
		rhi::Format format;
		DXGI_FORMAT dxgi;
		uint32_t bytes;
		uint32_t texel;
		std::array<uint8_t, 4> expected;  // red, green, blue, alpha, each within one step
	};
	constexpr Case kCases[] = {
		{ "B5G6R5", rhi::Format::B5G6R5_UNorm, DXGI_FORMAT_B5G6R5_UNORM, 2, 20u | (20u << 5) | (5u << 11), { 41, 81, 165, 255 } },
		{ "B5G5R5A1", rhi::Format::B5G5R5A1_UNorm, DXGI_FORMAT_B5G5R5A1_UNORM, 2, 20u | (10u << 5) | (5u << 10), { 41, 82, 165, 0 } },
		{ "B4G4R4A4", rhi::Format::B4G4R4A4_UNorm, DXGI_FORMAT_B4G4R4A4_UNORM, 2, 9u | (4u << 4) | (1u << 8) | (14u << 12), { 17, 68, 153, 238 } },
		// Exponent 15 makes a channel its nine bits over 512.
		{ "R9G9B9E5", rhi::Format::R9G9B9E5_SharedExp, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, 4, 128u | (256u << 9) | (384u << 18) | (15u << 27), { 64, 128, 191, 255 } },
	};
	constexpr uint32_t kCaseCount = static_cast<uint32_t>(std::size(kCases));
	constexpr uint32_t kTexels = 4;  // a texture's side, and a column's width
	constexpr rhi::Format kColorFormat = rhi::Format::R8G8B8A8_UNorm;

	bool Check(rhi::Result result, const char* operation) {
		if (rhi::IsOk(result)) return true;
		std::fprintf(stderr, "%s failed: %s\n", operation, rhi::ResultName(result));
		return false;
	}

	std::vector<uint8_t> ReadBytes(const char* name) {
		std::ifstream file(std::filesystem::path(BASICRHI_PACKED_FORMAT_SPIRV_DIR) / name, std::ios::binary | std::ios::ate);
		if (!file) {
			std::fprintf(stderr, "cannot open %s\n", name);
			return {};
		}
		std::vector<uint8_t> bytes(static_cast<size_t>(file.tellg()));
		file.seekg(0);
		file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		return bytes;
	}

	bool Run(rhi::Device& device) {
		const auto vs = ReadBytes("VSMain.spv"), ps = ReadBytes("PSMain.spv");
		if (vs.empty() || ps.empty()) return false;

		const rhi::PushConstantRangeDesc push{ .visibility = rhi::ShaderStage::All, .num32BitValues = 1, .set = 0, .binding = 0 };
		rhi::PipelineLayoutPtr layout;
		if (!Check(device.CreatePipelineLayout(rhi::PipelineLayoutDesc{ .ranges = {}, .pushConstants = { &push, 1 }, .staticSamplers = {}, .flags = rhi::PF_None }, layout),
				"CreatePipelineLayout")) return false;
		rhi::SubobjLayout subobjLayout{ layout->GetHandle() };
		rhi::SubobjShader vertex{ rhi::ShaderStage::Vertex, { vs.data(), static_cast<uint32_t>(vs.size()) }, "VSMain" };
		rhi::SubobjShader pixel{ rhi::ShaderStage::Pixel, { ps.data(), static_cast<uint32_t>(ps.size()) }, "PSMain" };
		rhi::SubobjRaster raster{};
		raster.rs.cull = rhi::CullMode::None;
		rhi::SubobjDepth noDepth{};
		noDepth.ds.depthEnable = false;
		noDepth.ds.depthWrite = false;
		rhi::SubobjRTVs targets{};
		targets.rt.count = 1;
		targets.rt.formats[0] = kColorFormat;
		rhi::SubobjPrimitiveTopology topology{ rhi::PrimitiveTopology::TriangleList };
		const rhi::PipelineStreamItem items[] = { rhi::Make(subobjLayout), rhi::Make(vertex), rhi::Make(pixel), rhi::Make(raster), rhi::Make(noDepth),
			rhi::Make(targets), rhi::Make(topology) };
		rhi::PipelinePtr pipeline;
		if (!Check(device.CreatePipeline(items, static_cast<uint32_t>(std::size(items)), pipeline), "CreatePipeline")) return false;

		rhi::DescriptorHeapPtr rtvHeap, resourceHeap, samplerHeap;
		if (!Check(device.CreateDescriptorHeap({ rhi::DescriptorHeapType::RTV, 1, false, "PackedFormatSmokeRTV" }, rtvHeap), "CreateDescriptorHeap RTV") ||
			!Check(device.CreateDescriptorHeap({ rhi::DescriptorHeapType::CbvSrvUav, kCaseCount, true, "PackedFormatSmokeResources" }, resourceHeap), "CreateDescriptorHeap CbvSrvUav") ||
			!Check(device.CreateDescriptorHeap({ rhi::DescriptorHeapType::Sampler, 1, true, "PackedFormatSmokeSamplers" }, samplerHeap), "CreateDescriptorHeap Sampler")) return false;

		auto queue = device.GetQueue(rhi::QueueKind::Graphics);
		rhi::CommandAllocatorPtr allocator;
		rhi::CommandListPtr listPtr;
		if (!queue || !Check(device.CreateCommandAllocator(rhi::QueueKind::Graphics, allocator), "CreateCommandAllocator") ||
			!Check(device.CreateCommandList(rhi::QueueKind::Graphics, allocator.Get(), listPtr), "CreateCommandList")) return false;
		rhi::CommandList& list = listPtr.Get();

		std::array<rhi::ResourcePtr, kCaseCount> textures, uploads;
		for (uint32_t i = 0; i < kCaseCount; ++i) {
			const Case& test = kCases[i];
			rhi::FormatSupport support{};
			if (rhi::helpers::ToRHI(test.dxgi) != test.format || rhi::helpers::BytesPerBlock(test.format) != test.bytes || rhi::FormatByteSize(test.format) != test.bytes) {
				std::fprintf(stderr, "%s: its DXGI format or texel size is wrong\n", test.name);
				return false;
			}
			if (!Check(device.QueryFormatSupport(test.format, support), "QueryFormatSupport") || !(support.usage & rhi::FU_ShaderResource)) {
				std::fprintf(stderr, "%s cannot be a shader resource\n", test.name);
				return false;
			}
			if (!Check(device.CreateCommittedResource(rhi::helpers::ResourceDesc::Tex2D(rhi::ContentLifetime::Transient, test.format, rhi::HeapType::DeviceLocal, kTexels, kTexels,
					1, 1, 1, rhi::ResourceLayout::Undefined, nullptr, {}, test.name), textures[i]), test.name)) return false;
			rhi::CopyableFootprint footprint{};
			const auto info = device.GetCopyableFootprints(rhi::FootprintRangeDesc{ .texture = textures[i]->GetHandle() }, &footprint, 1);
			if (info.count != 1 || !Check(device.CreateCommittedResource(rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, info.totalBytes,
					rhi::HeapType::Upload, {}, "PackedFormatSmokeUpload"), uploads[i]), "CreateCommittedResource upload")) return false;
			void* mapped = nullptr;
			uploads[i]->Map(&mapped, 0, info.totalBytes);
			if (!mapped) return false;
			for (uint32_t y = 0; y < kTexels; ++y)
				for (uint32_t x = 0; x < kTexels; ++x)
					std::memcpy(static_cast<uint8_t*>(mapped) + footprint.offset + y * footprint.rowPitch + x * test.bytes, &test.texel, test.bytes);
			uploads[i]->Unmap(0, info.totalBytes);

			// The view names the format, as the renderer's do.
			rhi::SrvDesc srv{};
			srv.dimension = rhi::SrvDim::Texture2D;
			srv.formatOverride = test.format;
			srv.tex2D.mipLevels = 1;
			if (!Check(device.CreateShaderResourceView({ resourceHeap->GetHandle(), i }, textures[i]->GetHandle(), srv), "CreateShaderResourceView")) return false;

			const rhi::TextureBarrier toCopy{ .texture = textures[i]->GetHandle(), .range = {}, .beforeSync = rhi::ResourceSyncState::None,
				.afterSync = rhi::ResourceSyncState::Copy, .beforeAccess = rhi::ResourceAccessType::None, .afterAccess = rhi::ResourceAccessType::CopyDest,
				.beforeLayout = rhi::ResourceLayout::Undefined, .afterLayout = rhi::ResourceLayout::CopyDest, .discard = true };
			list.Barriers(rhi::BarrierBatch{ .textures = { &toCopy, 1 } });
			list.CopyBufferToTexture(rhi::BufferTextureCopyFootprint{ .texture = textures[i]->GetHandle(), .buffer = uploads[i]->GetHandle(), .mip = 0, .arraySlice = 0,
				.footprint = footprint });
			const rhi::TextureBarrier toRead{ .texture = textures[i]->GetHandle(), .range = {}, .beforeSync = rhi::ResourceSyncState::Copy,
				.afterSync = rhi::ResourceSyncState::PixelShading, .beforeAccess = rhi::ResourceAccessType::CopyDest, .afterAccess = rhi::ResourceAccessType::ShaderResource,
				.beforeLayout = rhi::ResourceLayout::CopyDest, .afterLayout = rhi::ResourceLayout::ShaderResource, .discard = false };
			list.Barriers(rhi::BarrierBatch{ .textures = { &toRead, 1 } });
		}

		rhi::ClearValue clear{};
		clear.format = kColorFormat;
		rhi::ResourcePtr color, readback;
		if (!Check(device.CreateCommittedResource(rhi::helpers::ResourceDesc::Tex2D(rhi::ContentLifetime::Transient, kColorFormat, rhi::HeapType::DeviceLocal, kCaseCount * kTexels,
				kTexels, 1, 1, 1, rhi::ResourceLayout::Undefined, &clear, rhi::RF_AllowRenderTarget, "PackedFormatSmokeColor"), color), "CreateCommittedResource color") ||
			!Check(device.CreateRenderTargetView({ rtvHeap->GetHandle(), 0 }, color->GetHandle(), {}), "CreateRenderTargetView")) return false;
		rhi::CopyableFootprint footprint{};
		const auto info = device.GetCopyableFootprints(rhi::FootprintRangeDesc{ .texture = color->GetHandle() }, &footprint, 1);
		if (info.count != 1 || !Check(device.CreateCommittedResource(rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, info.totalBytes, rhi::HeapType::Readback, {},
				"PackedFormatSmokeReadback"), readback), "CreateCommittedResource readback")) return false;

		const rhi::TextureBarrier toTarget{ .texture = color->GetHandle(), .range = {}, .beforeSync = rhi::ResourceSyncState::None,
			.afterSync = rhi::ResourceSyncState::RenderTarget, .beforeAccess = rhi::ResourceAccessType::None, .afterAccess = rhi::ResourceAccessType::RenderTarget,
			.beforeLayout = rhi::ResourceLayout::Undefined, .afterLayout = rhi::ResourceLayout::RenderTarget, .discard = true };
		list.Barriers(rhi::BarrierBatch{ .textures = { &toTarget, 1 } });
		rhi::ColorAttachment attachment{};
		attachment.rtv = { rtvHeap->GetHandle(), 0 };
		attachment.loadOp = rhi::LoadOp::Clear;
		attachment.clear = clear;
		attachment.resource = color->GetHandle();
		list.SetDescriptorHeaps(resourceHeap->GetHandle(), samplerHeap->GetHandle());
		list.BindLayout(layout->GetHandle());
		list.BeginPass(rhi::PassBeginInfo{ .colors = { &attachment, 1 }, .width = kCaseCount * kTexels, .height = kTexels, .debugName = "PackedFormatSmoke" });
		list.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
		list.BindPipeline(pipeline->GetHandle());
		for (uint32_t i = 0; i < kCaseCount; ++i) {
			const rhi::ScissorRect column{ static_cast<int32_t>(i * kTexels), 0, static_cast<int32_t>((i + 1) * kTexels), static_cast<int32_t>(kTexels) };
			list.SetScissors({ &column, 1 });
			list.PushConstants(rhi::ShaderStage::All, 0, 0, 0, 1, &i);
			list.Draw(3, 1, 0, 0);
		}
		list.EndPass();
		const rhi::TextureBarrier toSource{ .texture = color->GetHandle(), .range = {}, .beforeSync = rhi::ResourceSyncState::RenderTarget,
			.afterSync = rhi::ResourceSyncState::Copy, .beforeAccess = rhi::ResourceAccessType::RenderTarget, .afterAccess = rhi::ResourceAccessType::CopySource,
			.beforeLayout = rhi::ResourceLayout::RenderTarget, .afterLayout = rhi::ResourceLayout::CopySource, .discard = false };
		list.Barriers(rhi::BarrierBatch{ .textures = { &toSource, 1 } });
		list.CopyTextureToBuffer(rhi::BufferTextureCopyFootprint{ .texture = color->GetHandle(), .buffer = readback->GetHandle(), .mip = 0, .arraySlice = 0,
			.footprint = footprint });
		if (!Check(list.EndChecked(), "CommandList::End")) return false;
		const rhi::CommandList lists[] = { list };
		if (!Check(queue.Submit(lists, {}), "Queue::Submit") || !Check(device.WaitIdle(), "Device::WaitIdle")) return false;

		void* mapped = nullptr;
		readback->Map(&mapped, 0, info.totalBytes);
		if (!mapped) return false;
		bool ok = true;
		for (uint32_t i = 0; i < kCaseCount; ++i) {
			const auto* read = static_cast<const uint8_t*>(mapped) + footprint.offset + footprint.rowPitch + (i * kTexels + 1) * 4;
			bool same = true;
			for (uint32_t channel = 0; channel < 4; ++channel)
				same = same && std::abs(int(read[channel]) - int(kCases[i].expected[channel])) <= 1;
			if (!same) {
				const auto& e = kCases[i].expected;
				std::fprintf(stderr, "%s reads %u %u %u %u, expected %u %u %u %u\n", kCases[i].name, read[0], read[1], read[2], read[3], e[0], e[1], e[2], e[3]);
				ok = false;
			}
		}
		readback->Unmap(0, 0);
		return ok;
	}
}

int main() {
	rhi::DeviceCreateInfo createInfo{};
	createInfo.backend = rhi::Backend::Vulkan;
	createInfo.enableDebug = true;
	rhi::DevicePtr device;
	if (!Check(rhi::CreateVulkanDevice(createInfo, device), "CreateVulkanDevice")) return 1;
	const bool ok = Run(device.Get());
	device->CheckDebugMessages();
	if (!ok) return 1;
	std::puts("BasicRHIPackedFormatSmoke: success");
	return 0;
}
