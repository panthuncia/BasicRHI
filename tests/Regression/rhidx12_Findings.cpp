// Review 2026-12-26, area rhidx12: one finding per run, named by the first argument (F2 ... F9). Each run makes its own D3D12 device, checks a
// control first and prints CONTROL ok, then OK <id> or BUG <id>. Returns 0: correct, 1: the bug, 2: a control or the setup failed, 77: skipped.
// Modelled on tests/D3D12PushIndexSmoke.cpp. F3, F4 and F6 submit one small list each; F9 submits signals alone; the others submit nothing.
#include <Windows.h>

#include "rhi.h"
#include "rhi_helpers.h"
#include "rhi_interop_dx12.h"
#include "rhi_conversions_dx12.h"

#include <d3dcompiler.h>

#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <string_view>
#include <vector>

namespace {
	constexpr int kOk = 0, kBug = 1, kBroken = 2, kSkipped = 77;
	constexpr uint32_t kSize = 16;
	constexpr rhi::Format kFormat = rhi::Format::R8G8B8A8_UNorm;

	bool Check(rhi::Result result, const char* operation) {
		if (rhi::IsOk(result)) return true;
		std::fprintf(stderr, "%s failed: %s\n", operation, rhi::ResultName(result));
		return false;
	}
	int Broken(const char* what) {
		std::printf("CONTROL failed: %s\n", what);
		return kBroken;
	}
	void ControlOk() {
		std::puts("CONTROL ok");
		std::fflush(stdout);
	}

	bool Compile(const char* source, const char* entry, const char* target, std::vector<uint8_t>& out) {
		ID3DBlob* code = nullptr;
		ID3DBlob* errors = nullptr;
		const HRESULT hr = D3DCompile(source, std::strlen(source), "rhidx12_Findings", nullptr, nullptr, entry, target, 0, 0, &code, &errors);
		if (FAILED(hr)) std::fprintf(stderr, "D3DCompile %s failed: %s\n", entry, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "");
		if (SUCCEEDED(hr)) {
			const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
			out.assign(bytes, bytes + code->GetBufferSize());
		}
		if (errors) errors->Release();
		if (code) code->Release();
		return SUCCEEDED(hr);
	}

	constexpr const char* kVertexShader = R"(
float4 VSMain(uint id : SV_VertexID) : SV_Position {
	float2 uv = float2((id << 1) & 2, id & 2);
	return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
)";

	rhi::Result MakePipeline(rhi::Device& device, const rhi::PipelineLayoutPtr& layout, const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps, rhi::PipelinePtr& out) {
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
		targets.rt.formats[0] = kFormat;
		rhi::SubobjPrimitiveTopology topology{ rhi::PrimitiveTopology::TriangleList };
		const rhi::PipelineStreamItem items[] = { rhi::Make(subobjLayout), rhi::Make(vertex), rhi::Make(pixel), rhi::Make(raster), rhi::Make(noDepth),
			rhi::Make(targets), rhi::Make(topology) };
		return device.CreatePipeline(items, static_cast<uint32_t>(std::size(items)), out);
	}

	bool MakeHeap(rhi::Device& device, uint32_t capacity, bool visible, rhi::DescriptorHeapType type, const char* name, rhi::DescriptorHeapPtr& out) {
		rhi::DescriptorHeapDesc desc{};
		desc.capacity = capacity;
		desc.shaderVisible = visible;
		desc.type = type;
		desc.debugName = name;
		return Check(device.CreateDescriptorHeap(desc, out), name);
	}

	bool MakeBuffer(rhi::Device& device, uint64_t bytes, rhi::HeapType heap, const char* name, rhi::ResourcePtr& out) {
		return Check(device.CreateCommittedResource(rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, bytes, heap, {}, name), out), name);
	}

	/** Clears a kSize x kSize RGBA8 target to 0, runs `record` inside a pass on it, and reads its texels back. */
	bool Render(rhi::Device& device, const std::function<void(rhi::CommandList&)>& bind, const std::function<void(rhi::CommandList&)>& record, std::vector<uint32_t>& texels) {
		rhi::ClearValue clear{};
		clear.format = kFormat;
		rhi::ResourcePtr color, readback;
		rhi::DescriptorHeapPtr rtvHeap;
		if (!Check(device.CreateCommittedResource(rhi::helpers::ResourceDesc::Tex2D(rhi::ContentLifetime::Transient, kFormat, rhi::HeapType::DeviceLocal, kSize, kSize, 1, 1, 1,
					rhi::ResourceLayout::Undefined, &clear, rhi::RF_AllowRenderTarget, "ReviewColor"), color), "CreateCommittedResource color") ||
			!MakeHeap(device, 1, false, rhi::DescriptorHeapType::RTV, "ReviewRtv", rtvHeap) ||
			!Check(device.CreateRenderTargetView({ rtvHeap->GetHandle(), 0 }, color->GetHandle(), {}), "CreateRenderTargetView")) {
			return false;
		}
		rhi::CopyableFootprint footprint{};
		const rhi::CopyableFootprintsInfo info = device.GetCopyableFootprints(rhi::FootprintRangeDesc{ .texture = color->GetHandle() }, &footprint, 1);
		if (info.count != 1 || !MakeBuffer(device, info.totalBytes, rhi::HeapType::Readback, "ReviewReadback", readback)) return false;

		rhi::Queue queue = device.GetQueue(rhi::QueueKind::Graphics);
		rhi::CommandAllocatorPtr allocator;
		rhi::CommandListPtr listPtr;
		if (!Check(device.CreateCommandAllocator(rhi::QueueKind::Graphics, allocator), "CreateCommandAllocator") ||
			!Check(device.CreateCommandList(rhi::QueueKind::Graphics, allocator.Get(), listPtr), "CreateCommandList")) {
			return false;
		}
		rhi::CommandList& list = listPtr.Get();
		const rhi::TextureBarrier toTarget{ .texture = color->GetHandle(), .range = {}, .beforeSync = rhi::ResourceSyncState::None,
			.afterSync = rhi::ResourceSyncState::RenderTarget, .beforeAccess = rhi::ResourceAccessType::None, .afterAccess = rhi::ResourceAccessType::RenderTarget,
			.beforeLayout = rhi::ResourceLayout::Undefined, .afterLayout = rhi::ResourceLayout::RenderTarget, .discard = true };
		list.Barriers(rhi::BarrierBatch{ .textures = { &toTarget, 1 } });
		rhi::ColorAttachment attachment{};
		attachment.rtv = { rtvHeap->GetHandle(), 0 };
		attachment.loadOp = rhi::LoadOp::Clear;
		attachment.clear = clear;
		attachment.resource = color->GetHandle();
		bind(list);
		list.BeginPass(rhi::PassBeginInfo{ .colors = { &attachment, 1 }, .width = kSize, .height = kSize, .debugName = "Review" });
		list.SetPrimitiveTopology(rhi::PrimitiveTopology::TriangleList);
		record(list);
		list.EndPass();
		const rhi::TextureBarrier toCopy{ .texture = color->GetHandle(), .range = {}, .beforeSync = rhi::ResourceSyncState::RenderTarget, .afterSync = rhi::ResourceSyncState::Copy,
			.beforeAccess = rhi::ResourceAccessType::RenderTarget, .afterAccess = rhi::ResourceAccessType::CopySource,
			.beforeLayout = rhi::ResourceLayout::RenderTarget, .afterLayout = rhi::ResourceLayout::CopySource, .discard = false };
		list.Barriers(rhi::BarrierBatch{ .textures = { &toCopy, 1 } });
		list.CopyTextureToBuffer(rhi::BufferTextureCopyFootprint{ .texture = color->GetHandle(), .buffer = readback->GetHandle(), .mip = 0, .arraySlice = 0, .footprint = footprint });
		if (!Check(list.EndChecked(), "CommandList::End")) return false;
		const rhi::CommandList lists[] = { list };
		if (!Check(queue.Submit(lists, {}), "Queue::Submit") || !Check(device.WaitIdle(), "Device::WaitIdle")) return false;

		void* mapped = nullptr;
		readback->Map(&mapped, 0, info.totalBytes);
		if (!mapped) return false;
		texels.resize(kSize * kSize);
		for (uint32_t y = 0; y < kSize; ++y)
			std::memcpy(texels.data() + y * kSize, static_cast<const uint8_t*>(mapped) + footprint.offset + uint64_t(y) * footprint.rowPitch, kSize * sizeof(uint32_t));
		readback->Unmap(0, 0);
		return true;
	}

	// F2: a mip range of several array slices. FootprintRangeDesc asks for mipCount mips of each slice, so mip 1 of an 8x8 texture's two
	// slices is 4x4 twice. The Vulkan backend loops over slices, then mips.
	int F2(rhi::Device& device) {
		rhi::ResourcePtr texture;
		if (!Check(device.CreateCommittedResource(rhi::helpers::ResourceDesc::Tex2D(rhi::ContentLifetime::Transient, kFormat, rhi::HeapType::DeviceLocal, 8, 8, 2, 1, 2,
				rhi::ResourceLayout::Common, nullptr, {}, "ReviewArray"), texture), "CreateCommittedResource")) {
			return Broken("texture");
		}
		rhi::CopyableFootprint all[4]{};
		const auto allInfo = device.GetCopyableFootprints(rhi::FootprintRangeDesc{ .texture = texture->GetHandle(), .firstMip = 0, .mipCount = 2, .firstArraySlice = 0, .arraySize = 2 }, all, 4);
		if (allInfo.count != 4 || all[0].width != 8 || all[1].width != 4 || all[2].width != 8 || all[3].width != 4) return Broken("the whole texture's footprints");
		ControlOk();
		rhi::CopyableFootprint one[2]{};
		const auto info = device.GetCopyableFootprints(rhi::FootprintRangeDesc{ .texture = texture->GetHandle(), .firstMip = 1, .mipCount = 1, .firstArraySlice = 0, .arraySize = 2 }, one, 2);
		if (info.count != 2 || one[0].width != 4 || one[0].height != 4 || one[1].width != 4 || one[1].height != 4) {
			std::printf("BUG F2: expected mip 1 of both slices, 4x4 and 4x4, got %u footprints, %ux%u and %ux%u\n", info.count, one[0].width, one[0].height, one[1].width, one[1].height);
			return kBug;
		}
		std::puts("OK F2");
		return kOk;
	}

	rhi::SamplerDesc BorderSampler(rhi::BorderPreset preset) {
		rhi::SamplerDesc sampler{};
		sampler.minFilter = sampler.magFilter = rhi::Filter::Nearest;
		sampler.mipFilter = rhi::MipFilter::Nearest;
		sampler.addressU = sampler.addressV = sampler.addressW = rhi::AddressMode::Border;
		sampler.borderPreset = preset;
		return sampler;
	}

	// F3: a static sampler's border preset. SamplerDesc::borderPreset is "guaranteed portable across APIs": OpaqueWhite reads 1 outside the texture.
	// F3a: StaticSamplerDesc::arrayCount. The layout declares registers binding to binding + arrayCount - 1, so a pipeline that uses them is made.
	int F3(rhi::Device& device, bool array) {
		constexpr const char* kBorder = R"(
Texture2D<float4> tex : register(t0);
SamplerState white : register(s0);
SamplerState transparent : register(s1);
float4 PSMain() : SV_Target {
	return float4(tex.SampleLevel(white, float2(2.5, 2.5), 0).r, tex.SampleLevel(transparent, float2(2.5, 2.5), 0).r, 1, 1);
}
)";
		// Two registers and not an HLSL array: D3D12 refuses static samplers for a sampler array, however many entries declare it.
		constexpr const char* kArray = R"(
Texture2D<float4> tex : register(t0);
SamplerState first : register(s0);
SamplerState second : register(s1);
float4 PSMain() : SV_Target { return tex.SampleLevel(first, float2(0.5, 0.5), 0) + tex.SampleLevel(second, float2(0.5, 0.5), 0); }
)";
		std::vector<uint8_t> vs, ps;
		if (!Compile(kVertexShader, "VSMain", "vs_5_1", vs) || !Compile(array ? kArray : kBorder, "PSMain", "ps_5_1", ps)) return Broken("shaders");
		rhi::PushConstantRangeDesc root{ .visibility = rhi::ShaderStage::All, .num32BitValues = 4, .set = 0, .binding = 0 };
		rhi::LayoutBindingRange range{};
		range.visibility = rhi::ShaderStage::Pixel;
		range.source = rhi::LayoutRangeSource::PushIndex;
		range.shaderResources = true;
		rhi::StaticSamplerDesc samplers[2]{};
		samplers[0].sampler = BorderSampler(rhi::BorderPreset::OpaqueWhite);
		samplers[1].sampler = BorderSampler(rhi::BorderPreset::TransparentBlack);
		samplers[1].binding = 1;
		const auto makeLayout = [&](uint32_t count, rhi::PipelineLayoutPtr& out) {
			return Check(device.CreatePipelineLayout(rhi::PipelineLayoutDesc{ .ranges = { &range, 1 }, .pushConstants = { &root, 1 }, .staticSamplers = { samplers, count },
				.flags = rhi::PF_None }, out), "CreatePipelineLayout");
		};
		rhi::PipelineLayoutPtr layout;
		rhi::PipelinePtr pipeline;
		if (!makeLayout(2, layout) || !Check(MakePipeline(device, layout, vs, ps, pipeline), "CreatePipeline")) return Broken("the pipeline with two sampler entries");
		if (array) {
			ControlOk();
			samplers[0].arrayCount = 2;
			rhi::PipelineLayoutPtr arrayLayout;
			rhi::PipelinePtr arrayPipeline;
			const bool made = makeLayout(1, arrayLayout);
			const rhi::Result result = made ? MakePipeline(device, arrayLayout, vs, ps, arrayPipeline) : rhi::Result::Failed;
			if (!rhi::IsOk(result)) {
				std::printf("BUG F3a: expected a pipeline that uses s0 and s1 of a static sampler with arrayCount 2, got %s\n", rhi::ResultName(result));
				return kBug;
			}
			std::puts("OK F3a");
			return kOk;
		}

		rhi::ResourcePtr texture;
		rhi::DescriptorHeapPtr resources, samplerHeap;
		if (!Check(device.CreateCommittedResource(rhi::helpers::ResourceDesc::Tex2D(rhi::ContentLifetime::Transient, kFormat, rhi::HeapType::DeviceLocal, 4, 4, 1, 1, 1,
				rhi::ResourceLayout::ShaderResource, nullptr, {}, "ReviewTexture"), texture), "CreateCommittedResource") ||
			!MakeHeap(device, 4, true, rhi::DescriptorHeapType::CbvSrvUav, "ReviewResources", resources) ||
			!MakeHeap(device, 1, true, rhi::DescriptorHeapType::Sampler, "ReviewSamplers", samplerHeap)) {
			return Broken("setup");
		}
		rhi::SrvDesc view{};
		view.dimension = rhi::SrvDim::Texture2D;
		view.formatOverride = kFormat;
		view.tex2D.mostDetailedMip = 0;
		view.tex2D.mipLevels = 1;
		view.tex2D.planeSlice = 0;
		view.tex2D.minLodClamp = 0.0f;
		if (!Check(device.CreateShaderResourceView({ resources->GetHandle(), 1 }, texture->GetHandle(), view), "CreateShaderResourceView")) return Broken("the view");
		std::vector<uint32_t> texels;
		const uint32_t slot = 1;
		if (!Render(device,
				[&](rhi::CommandList& list) {
					list.SetDescriptorHeaps(resources->GetHandle(), samplerHeap->GetHandle());
					list.BindLayout(layout->GetHandle());
					list.PushConstants(rhi::ShaderStage::AllGraphics, 0, 0, 0, 1, &slot);
				},
				[&](rhi::CommandList& list) {
					list.BindPipeline(pipeline->GetHandle());
					list.Draw(3, 1, 0, 0);
				},
				texels)) {
			return Broken("the draw");
		}
		const uint32_t texel = texels[kSize * kSize / 2 + kSize / 2];
		if (((texel >> 8) & 0xFF) != 0 || ((texel >> 16) & 0xFF) != 255) return Broken("the transparent border or the draw itself");
		ControlOk();
		if ((texel & 0xFF) != 255) {
			std::printf("BUG F3: expected 255 from the OpaqueWhite border, got %u\n", texel & 0xFF);
			return kBug;
		}
		std::puts("OK F3");
		return kOk;
	}

	// F4: per-command constants over a PushAddress buffer's address. The buffer "reads the buffer whose device address is push data itself"
	// (LayoutRangeSource::PushAddress), so the command's own address must count, or the signature must be refused as one over a PushIndex slot is.
	int F4(rhi::Device& device) {
		constexpr const char* kPixel = R"(
cbuffer Addressed : register(b0, space9) { uint4 value; };
float4 PSMain() : SV_Target { return float4(value.x / 255.0, 0, 1, 1); }
)";
		std::vector<uint8_t> vs, ps;
		if (!Compile(kVertexShader, "VSMain", "vs_5_1", vs) || !Compile(kPixel, "PSMain", "ps_5_1", ps)) return Broken("shaders");
		rhi::PushConstantRangeDesc root{ .visibility = rhi::ShaderStage::All, .num32BitValues = 4, .set = 0, .binding = 0 };
		rhi::LayoutBindingRange range{ .set = 9, .binding = 0, .count = 1, .visibility = rhi::ShaderStage::Pixel, .source = rhi::LayoutRangeSource::PushAddress,
			.addressRootIndex = 0, .addressOffset32 = 2 };
		rhi::PipelineLayoutPtr layout;
		rhi::PipelinePtr pipeline;
		if (!Check(device.CreatePipelineLayout(rhi::PipelineLayoutDesc{ .ranges = { &range, 1 }, .pushConstants = { &root, 1 }, .staticSamplers = {}, .flags = rhi::PF_None }, layout),
				"CreatePipelineLayout") ||
			!Check(MakePipeline(device, layout, vs, ps, pipeline), "CreatePipeline")) {
			return Broken("the pipeline");
		}
		rhi::ResourcePtr constants, arguments;
		rhi::DescriptorHeapPtr resources, samplerHeap;
		if (!MakeBuffer(device, 512, rhi::HeapType::Upload, "ReviewConstants", constants) || !MakeBuffer(device, 256, rhi::HeapType::Upload, "ReviewArguments", arguments) ||
			!MakeHeap(device, 4, true, rhi::DescriptorHeapType::CbvSrvUav, "ReviewResources", resources) ||
			!MakeHeap(device, 1, true, rhi::DescriptorHeapType::Sampler, "ReviewSamplers", samplerHeap)) {
			return Broken("setup");
		}
		const uint64_t first = device.GetBufferDeviceAddress({ constants->GetHandle(), 0 });
		const uint64_t second = first + 256;
		void* mapped = nullptr;
		constants->Map(&mapped, 0, 512);
		if (!first || !mapped) return Broken("the constant buffers");
		const uint32_t values[2][4] = { { 10, 0, 0, 0 }, { 200, 0, 0, 0 } };
		std::memcpy(mapped, values[0], sizeof(values[0]));
		std::memcpy(static_cast<uint8_t*>(mapped) + 256, values[1], sizeof(values[1]));
		constants->Unmap(0, 512);
		struct Command {
			uint32_t addressLow, addressHigh, vertices, instances, firstVertex, firstInstance;
		};
		const Command command{ static_cast<uint32_t>(second), static_cast<uint32_t>(second >> 32), 3, 1, 0, 0 };
		mapped = nullptr;
		arguments->Map(&mapped, 0, 256);
		if (!mapped) return Broken("the argument buffer");
		std::memcpy(mapped, &command, sizeof(command));
		arguments->Unmap(0, 256);

		rhi::IndirectArg args[2]{};
		args[0].kind = rhi::IndirectArgKind::Constant;
		args[0].u.rootConstants = { 0, 0, 1 };
		args[1].kind = rhi::IndirectArgKind::Draw;
		rhi::CommandSignaturePtr apart, signature;
		if (!Check(device.CreateCommandSignature(rhi::CommandSignatureDesc{ .args = { args, 2 }, .byteStride = 20 }, layout->GetHandle(), apart), "CreateCommandSignature (dword 0)"))
			return Broken("a signature beside the address");
		args[0].u.rootConstants = { 0, 2, 2 };
		const rhi::Result made = device.CreateCommandSignature(rhi::CommandSignatureDesc{ .args = { args, 2 }, .byteStride = sizeof(Command) }, layout->GetHandle(), signature);
		if (!rhi::IsOk(made)) {
			ControlOk();
			std::printf("OK F4: the signature is refused (%s)\n", rhi::ResultName(made));
			return kOk;
		}

		std::vector<uint32_t> texels;
		const rhi::ScissorRect whole{ 0, 0, kSize, kSize };
		const rhi::Viewport top{ 0.0f, 0.0f, float(kSize), float(kSize / 2), 0.0f, 1.0f };
		const rhi::Viewport bottom{ 0.0f, float(kSize / 2), float(kSize), float(kSize / 2), 0.0f, 1.0f };
		if (!Render(device,
				[&](rhi::CommandList& list) {
					list.SetDescriptorHeaps(resources->GetHandle(), samplerHeap->GetHandle());
					list.BindLayout(layout->GetHandle());
					list.PushConstants(rhi::ShaderStage::AllGraphics, 0, 0, 2, 2, reinterpret_cast<const uint32_t*>(&first));
				},
				[&](rhi::CommandList& list) {
					list.BindPipeline(pipeline->GetHandle());
					list.SetScissors({ &whole, 1 });
					list.SetViewports({ &top, 1 });
					list.Draw(3, 1, 0, 0);
					list.SetViewports({ &bottom, 1 });
					list.ExecuteIndirect(signature->GetHandle(), arguments->GetHandle(), 0, {}, 0, 1);
				},
				texels)) {
			return Broken("the draws");
		}
		const uint32_t direct = texels[kSize * (kSize / 4) + 4], indirect = texels[kSize * (3 * kSize / 4) + 4];
		if ((direct & 0xFF) != 10 || ((direct >> 16) & 0xFF) != 255 || ((indirect >> 16) & 0xFF) != 255) return Broken("the direct draw's constant or the indirect draw");
		ControlOk();
		if ((indirect & 0xFF) != 200) {
			std::printf("BUG F4: expected 200, the buffer at the command's own address (or a refused signature), got %u (10 is the buffer pushed before)\n", indirect & 0xFF);
			return kBug;
		}
		std::puts("OK F4");
		return kOk;
	}

	// F5: the CPU input of several work graph nodes. D3D12_MULTI_NODE_CPU_INPUT needs pNodeInputs, and the stride of the native array it points at.
	int F5() {
		const uint32_t records[2] = { 1, 2 };
		rhi::WorkGraphNodeCpuInput nodes[2]{};
		nodes[0] = { .entryPointIndex = 3, .numRecords = 1, .pRecords = &records[0], .recordByteStride = 4 };
		nodes[1] = { .entryPointIndex = 5, .numRecords = 1, .pRecords = &records[1], .recordByteStride = 4 };
		rhi::WorkGraphMultiNodeCpuInput input{};
		input.numNodeInputs = 2;
		input.nodeInputs = nodes;
		input.nodeInputByteStride = sizeof(rhi::WorkGraphNodeCpuInput);
		std::vector<D3D12_NODE_CPU_INPUT> native;
		const D3D12_MULTI_NODE_CPU_INPUT out = rhi::ToDX(input, native);
		if (native.size() != 2 || native[0].EntrypointIndex != 3 || native[1].EntrypointIndex != 5 || native[1].pRecords != &records[1] || out.NumNodeInputs != 2)
			return Broken("the converted nodes");
		ControlOk();
		if (out.pNodeInputs != native.data() || out.NodeInputStrideInBytes != sizeof(D3D12_NODE_CPU_INPUT)) {
			std::printf("BUG F5: expected pNodeInputs %p, got %p (stride %llu)\n", static_cast<const void*>(native.data()), static_cast<const void*>(out.pNodeInputs),
				static_cast<unsigned long long>(out.NodeInputStrideInBytes));
			return kBug;
		}
		std::puts("OK F5");
		return kOk;
	}

	// F6: a submission with an invalid signal. The Vulkan backend checks the signals before it submits, and D3D12's other refusals say
	// "nothing of this submission runs", so a Submit that fails must not have run its lists.
	int F6(rhi::Device& device) {
		constexpr uint32_t kValue = 0xC0FFEE01u;
		rhi::ResourcePtr source, targets[2];
		if (!MakeBuffer(device, 256, rhi::HeapType::Upload, "ReviewSource", source) || !MakeBuffer(device, 256, rhi::HeapType::Readback, "ReviewTarget0", targets[0]) ||
			!MakeBuffer(device, 256, rhi::HeapType::Readback, "ReviewTarget1", targets[1])) {
			return Broken("buffers");
		}
		void* mapped = nullptr;
		source->Map(&mapped, 0, 256);
		if (!mapped) return Broken("map");
		std::memcpy(mapped, &kValue, sizeof(kValue));
		source->Unmap(0, 256);
		for (auto& target : targets) {
			mapped = nullptr;
			target->Map(&mapped, 0, 256);
			if (!mapped) return Broken("map");
			std::memset(mapped, 0, 256);
			target->Unmap(0, 256);
		}
		rhi::TimelinePtr timeline;
		if (!Check(device.CreateTimeline(timeline, 0, "ReviewTimeline"), "CreateTimeline")) return Broken("timeline");
		rhi::Queue queue = device.GetQueue(rhi::QueueKind::Graphics);
		rhi::CommandAllocatorPtr allocators[2];
		rhi::CommandListPtr lists[2];
		uint32_t got[2]{};
		rhi::Result results[2]{};
		for (uint32_t i = 0; i < 2; ++i) {
			if (!Check(device.CreateCommandAllocator(rhi::QueueKind::Graphics, allocators[i]), "CreateCommandAllocator") ||
				!Check(device.CreateCommandList(rhi::QueueKind::Graphics, allocators[i].Get(), lists[i]), "CreateCommandList")) {
				return Broken("lists");
			}
			lists[i]->CopyBufferRegion(targets[i]->GetHandle(), 0, source->GetHandle(), 0, 4);
			if (!Check(lists[i]->EndChecked(), "CommandList::End")) return Broken("lists");
			const rhi::CommandList submitted[] = { lists[i].Get() };
			const rhi::TimelinePoint signal{ timeline->GetHandle(), i == 0 ? 1ull : 0ull };  // 0 is never a valid signal
			results[i] = queue.Submit(submitted, rhi::SubmitDesc{ .signals = { &signal, 1 } });
			if (!Check(device.WaitIdle(), "WaitIdle")) return Broken("WaitIdle");
			mapped = nullptr;
			targets[i]->Map(&mapped, 0, 256);
			if (!mapped) return Broken("map");
			std::memcpy(&got[i], mapped, sizeof(uint32_t));
			targets[i]->Unmap(0, 0);
		}
		if (!rhi::IsOk(results[0]) || got[0] != kValue) return Broken("the valid submission");
		if (rhi::IsOk(results[1])) return Broken("a signal of value 0 was accepted");
		ControlOk();
		if (got[1] != 0) {
			std::printf("BUG F6: expected the refused submission (%s) not to run, got its copy done (0x%08X)\n", rhi::ResultName(results[1]), got[1]);
			return kBug;
		}
		std::puts("OK F6");
		return kOk;
	}

	// F7: rhi.h, CopyShaderResourceViews: "InvalidArgument, with nothing copied, when a source slot never held such a view."
	int F7(rhi::Device& device) {
		rhi::DescriptorHeapPtr heap;
		rhi::ResourcePtr live, gone;
		if (!MakeHeap(device, 16, true, rhi::DescriptorHeapType::CbvSrvUav, "ReviewResources", heap) || !MakeBuffer(device, 256, rhi::HeapType::Upload, "ReviewLive", live) ||
			!MakeBuffer(device, 256, rhi::HeapType::Upload, "ReviewGone", gone)) {
			return Broken("setup");
		}
		rhi::SrvDesc view{};
		view.dimension = rhi::SrvDim::Buffer;
		view.buffer.kind = rhi::BufferViewKind::Raw;
		view.buffer.firstElement = 0;
		view.buffer.numElements = 4;
		view.buffer.structureByteStride = 0;
		const rhi::ResourceHandle stale = gone->GetHandle();
		gone.Reset();
		const uint32_t valid = 1, untouched = 2, failed = 5;
		if (!Check(device.CreateShaderResourceView({ heap->GetHandle(), valid }, live->GetHandle(), view), "CreateShaderResourceView")) return Broken("the valid view");
		if (rhi::IsOk(device.CreateShaderResourceView({ heap->GetHandle(), failed }, stale, view))) return Broken("a view of a destroyed buffer was made");
		if (!Check(device.CopyShaderResourceViews({ heap->GetHandle(), 10 }, { &valid, 1 }), "CopyShaderResourceViews")) return Broken("the copy of a valid view");
		if (device.CopyShaderResourceViews({ heap->GetHandle(), 11 }, { &untouched, 1 }) != rhi::Result::InvalidArgument) return Broken("an untouched slot was copied");
		ControlOk();
		const rhi::Result result = device.CopyShaderResourceViews({ heap->GetHandle(), 12 }, { &failed, 1 });
		if (result != rhi::Result::InvalidArgument) {
			std::printf("BUG F7: expected InvalidArgument from a slot whose only view failed to be made, got %s\n", rhi::ResultName(result));
			return kBug;
		}
		std::puts("OK F7");
		return kOk;
	}

	LONG WINAPI F8Crashed(EXCEPTION_POINTERS* info) {
		std::printf("BUG F8: expected InvalidArgument from HostWait on a destroyed timeline, got exception 0x%08lX\n", info->ExceptionRecord->ExceptionCode);
		std::fflush(stdout);
		TerminateProcess(GetCurrentProcess(), kBug);
		return EXCEPTION_EXECUTE_HANDLER;
	}

	// F8: HostWait on a copy of a destroyed timeline. The Vulkan backend returns InvalidArgument, as D3D12's own HostSignal does.
	int F8(rhi::Device& device) {
		rhi::TimelinePtr timeline;
		if (!Check(device.CreateTimeline(timeline, 1, "ReviewTimeline"), "CreateTimeline")) return Broken("timeline");
		if (timeline->HostWait(1, 1000) != rhi::Result::Ok) return Broken("HostWait on a live timeline");
		rhi::Timeline stale = timeline.Get();
		timeline.Reset();
		if (stale.HostSignal(2) != rhi::Result::InvalidArgument) return Broken("HostSignal on the destroyed timeline");
		ControlOk();
		SetUnhandledExceptionFilter(&F8Crashed);
		const rhi::Result result = stale.HostWait(1, 0);
		if (result != rhi::Result::InvalidArgument) {
			std::printf("BUG F8: expected InvalidArgument, got %s\n", rhi::ResultName(result));
			return kBug;
		}
		std::puts("OK F8");
		return kOk;
	}

	// F9: a signal that does not raise the queue's last value. Queue::Signal refuses it with InvalidArgument; Submit must not call it done.
	int F9(rhi::Device& device) {
		rhi::TimelinePtr timeline;
		if (!Check(device.CreateTimeline(timeline, 0, "ReviewTimeline"), "CreateTimeline")) return Broken("timeline");
		rhi::Queue queue = device.GetQueue(rhi::QueueKind::Graphics);
		if (!Check(queue.Signal({ timeline->GetHandle(), 5 }), "Queue::Signal")) return Broken("the first signal");
		const rhi::TimelinePoint lower{ timeline->GetHandle(), 3 };
		if (rhi::IsOk(queue.Signal(lower))) {
			std::puts("SKIPPED: this build has no monotonicity check");
			(void)device.WaitIdle();
			return kSkipped;
		}
		ControlOk();
		const rhi::Result result = queue.Submit({}, rhi::SubmitDesc{ .signals = { &lower, 1 } });
		(void)device.WaitIdle();
		if (rhi::IsOk(result)) {
			std::printf("BUG F9: expected an error as from Queue::Signal, got Ok with the signal of value 3 dropped (timeline at %llu)\n",
				static_cast<unsigned long long>(timeline->GetCompletedValue()));
			return kBug;
		}
		std::puts("OK F9");
		return kOk;
	}
}

int main(int argc, char** argv) {
	const std::string_view id = argc > 1 ? argv[1] : "";
	if (id == "F5") return F5();
	rhi::DeviceCreateInfo createInfo{};
	createInfo.backend = rhi::Backend::D3D12;
	createInfo.enableDebug = true;
	rhi::DevicePtr devicePtr;
	if (!Check(rhi::CreateD3D12Device(createInfo, devicePtr), "CreateD3D12Device")) return kBroken;
	rhi::Device& device = devicePtr.Get();
	if (id == "F2") return F2(device);
	if (id == "F3") return F3(device, false);
	if (id == "F3a") return F3(device, true);
	if (id == "F4") return F4(device);
	if (id == "F6") return F6(device);
	if (id == "F7") return F7(device);
	if (id == "F8") return F8(device);
	if (id == "F9") return F9(device);
	std::fprintf(stderr, "usage: rhidx12_Findings F2|F3|F3a|F4|F5|F6|F7|F8|F9\n");
	return kBroken;
}
