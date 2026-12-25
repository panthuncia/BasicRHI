// Pass captures on D3D12 (rhi_interop.h, BeginPassCapture). One list holds two passes and is submitted three times, as a render graph
// does with a kept list. "Smoke.Compute" dispatches through indirect arguments that are zero in the first submission, reads a table of
// heap slots, and adds to a history texture. "Smoke.Draw" blends that into a target. The capture is armed before the first submission:
// the compute pass must be dumped at the second one, the first with work. The dump must hold what the shaders reach, the contents
// before and after, and the draws around it must come out as without a capture.
// Usage: BasicRHID3D12PassCaptureSmoke <folder for the dumps> <folder with dxcompiler.dll>
#include "rhi.h"
#include "rhi_helpers.h"
#include "rhi_interop.h"
#include "rhi_interop_dx12.h"
#include "rhi_notes.h"

#include <dxcapi.h>
#include <wrl/client.h>

#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace {
	using Microsoft::WRL::ComPtr;
	constexpr uint32_t kSize = 64;
	enum Slot : uint32_t { Unused, Table, TableUav, Input, History, Output, Stats, StatsUav, HistoryView, OutputView, Count };

	constexpr const char* kShaders = R"(
cbuffer Root : register(b0) { uint table; float weight; uint scale; uint unused; };
[numthreads(8, 8, 1)] void CSMain(uint2 id : SV_DispatchThreadID) {
	ByteAddressBuffer slots = ResourceDescriptorHeap[table];
	Texture2D<float4> input = ResourceDescriptorHeap[slots.Load(0)];
	RWTexture2D<float4> history = ResourceDescriptorHeap[slots.Load(4)];
	RWTexture2D<float4> output = ResourceDescriptorHeap[slots.Load(8)];
	RWByteAddressBuffer stats = ResourceDescriptorHeap[slots.Load(12) + 1];
	SamplerState linearClamp = SamplerDescriptorHeap[0];
	const float4 color = input.SampleLevel(linearClamp, (id + 0.5) / 64.0, 0) * scale + history[id];
	output[id] = color;
	history[id] = color * weight;
	stats.InterlockedAdd(0, 1);
}
[numthreads(8, 8, 1)] void CSTwice(uint2 id : SV_DispatchThreadID) {
	ByteAddressBuffer slots = ResourceDescriptorHeap[table];
	RWTexture2D<float4> output = ResourceDescriptorHeap[slots.Load(8)];
	output[id] = output[id] * 2;
}
float4 VSMain(uint id : SV_VertexID) : SV_Position {
	const float2 uv = float2((id << 1) & 2, id & 2);
	return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}
float4 PSMain(float4 position : SV_Position) : SV_Target {
	ByteAddressBuffer slots = ResourceDescriptorHeap[table];
	Texture2D<float4> color = ResourceDescriptorHeap[slots.Load(16)];
	return color[uint2(position.xy)] * weight;
}
)";

	int g_failures = 0;
	void Expect(bool a_holds, const char* a_what) {
		if (a_holds) return;
		std::fprintf(stderr, "FAILED: %s\n", a_what);
		++g_failures;
	}
	void Need(rhi::Result a_result, const char* a_what) {
		if (rhi::IsOk(a_result)) return;
		std::fprintf(stderr, "%s failed: %s\n", a_what, rhi::ResultName(a_result));
		std::exit(1);
	}

	std::vector<uint8_t> Compile(IDxcCompiler3& a_compiler, const wchar_t* a_entry, const wchar_t* a_target) {
		DxcBuffer source{ kShaders, std::strlen(kShaders), DXC_CP_UTF8 };
		const wchar_t* arguments[]{ L"-E", a_entry, L"-T", a_target, L"-HV", L"2021" };
		ComPtr<IDxcResult> result;
		ComPtr<IDxcBlobUtf8> errors;
		ComPtr<IDxcBlob> code;
		if (SUCCEEDED(a_compiler.Compile(&source, arguments, static_cast<UINT32>(std::size(arguments)), nullptr, IID_PPV_ARGS(&result)))) {
			result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), nullptr);
			result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&code), nullptr);
		}
		if (!code || !code->GetBufferSize()) {
			std::fprintf(stderr, "DXC %ls: %s\n", a_entry, errors ? errors->GetStringPointer() : "");
			std::exit(1);
		}
		const auto* data = static_cast<const uint8_t*>(code->GetBufferPointer());
		return { data, data + code->GetBufferSize() };
	}

	uint32_t DebugLayerErrors(ID3D12Device* a_device) {
		ComPtr<ID3D12InfoQueue> queue;
		if (FAILED(a_device->QueryInterface(IID_PPV_ARGS(&queue)))) return 1;
		uint32_t errors = 0;
		for (UINT64 i = 0; i < queue->GetNumStoredMessages(); ++i) {
			SIZE_T bytes = 0;
			queue->GetMessage(i, nullptr, &bytes);
			std::vector<std::byte> storage(bytes);
			auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
			if (FAILED(queue->GetMessage(i, message, &bytes)) || message->Severity > D3D12_MESSAGE_SEVERITY_ERROR) continue;
			++errors;
			std::fprintf(stderr, "D3D12 error %d: %s\n", message->ID, message->pDescription);
		}
		return errors;
	}

	struct Captured {
		explicit Captured(rhi::CommandList& a_list, const char* a_name) :
			sink(rhi::dx12::BeginPassCapture(a_list, a_name)), scope(sink) {}
		~Captured() { rhi::dx12::EndPassCapture(sink); }
		rhi::notes::Sink* sink;
		rhi::notes::Scope scope;
	};
}

int main(int a_count, char** a_args) {
	if (a_count < 3) {
		std::fprintf(stderr, "usage: %s <dump folder> <dxcompiler folder>\n", a_args[0]);
		return 1;
	}
	const std::filesystem::path folder = a_args[1];
	std::filesystem::create_directories(folder);
	LoadLibraryW((std::filesystem::path(a_args[2]) / "dxil.dll").c_str());
	const HMODULE dxc = LoadLibraryW((std::filesystem::path(a_args[2]) / "dxcompiler.dll").c_str());
	ComPtr<IDxcCompiler3> compiler;
	if (!dxc || FAILED(reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(dxc, "DxcCreateInstance"))(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler)))) {
		std::fprintf(stderr, "no DXC in %s\n", a_args[2]);
		return 1;
	}

	rhi::DeviceCreateInfo createInfo{};
	createInfo.backend = rhi::Backend::D3D12;
	createInfo.enableDebug = true;
	rhi::DevicePtr devicePtr;
	Need(rhi::CreateD3D12Device(createInfo, devicePtr), "CreateD3D12Device");
	rhi::Device& device = devicePtr.Get();
	ID3D12Device* native = rhi::dx12::get_device(device);
	rhi::dx12::EnableCaptureTables(device);

	rhi::PushConstantRangeDesc root{ .visibility = rhi::ShaderStage::All, .num32BitValues = 4, .set = 0, .binding = 0 };
	rhi::PipelineLayoutPtr layout;
	Need(device.CreatePipelineLayout(rhi::PipelineLayoutDesc{ .ranges = {}, .pushConstants = { &root, 1 }, .staticSamplers = {}, .flags = rhi::PF_None }, layout), "CreatePipelineLayout");
	rhi::SubobjLayout layoutObject{ layout->GetHandle() };
	const auto compute = [&](const wchar_t* a_entry, rhi::PipelinePtr& a_out) {
		const auto code = Compile(*compiler.Get(), a_entry, L"cs_6_6");
		rhi::SubobjShader shader{ rhi::ShaderStage::Compute, { code.data(), static_cast<uint32_t>(code.size()) }, "main" };
		const rhi::PipelineStreamItem items[] = { rhi::Make(layoutObject), rhi::Make(shader) };
		Need(device.CreatePipeline(items, 2, a_out), "CreatePipeline compute");
	};
	rhi::PipelinePtr accumulate, twice, draw;
	compute(L"CSMain", accumulate);
	compute(L"CSTwice", twice);
	{
		const auto vs = Compile(*compiler.Get(), L"VSMain", L"vs_6_6"), ps = Compile(*compiler.Get(), L"PSMain", L"ps_6_6");
		rhi::SubobjShader vertex{ rhi::ShaderStage::Vertex, { vs.data(), static_cast<uint32_t>(vs.size()) }, "VSMain" };
		rhi::SubobjShader pixel{ rhi::ShaderStage::Pixel, { ps.data(), static_cast<uint32_t>(ps.size()) }, "PSMain" };
		rhi::SubobjRaster raster{};
		raster.rs.cull = rhi::CullMode::None;
		rhi::SubobjDepth depth{};
		depth.ds.depthEnable = depth.ds.depthWrite = false;
		rhi::SubobjRTVs targets{};
		targets.rt.count = 1;
		targets.rt.formats[0] = rhi::Format::R8G8B8A8_UNorm;
		rhi::SubobjPrimitiveTopology topology{ rhi::PrimitiveTopology::TriangleList };
		const rhi::PipelineStreamItem items[] = { rhi::Make(layoutObject), rhi::Make(vertex), rhi::Make(pixel), rhi::Make(raster), rhi::Make(depth), rhi::Make(targets), rhi::Make(topology) };
		Need(device.CreatePipeline(items, static_cast<uint32_t>(std::size(items)), draw), "CreatePipeline draw");
	}
	rhi::IndirectArg argument{};
	argument.kind = rhi::IndirectArgKind::Dispatch;
	rhi::CommandSignaturePtr signature;
	Need(device.CreateCommandSignature(rhi::CommandSignatureDesc{ .args = { &argument, 1 }, .byteStride = 12 }, {}, signature), "CreateCommandSignature");

	const auto buffer = [&](uint64_t a_bytes, rhi::HeapType a_heap, rhi::ResourceFlags a_flags, const char* a_name) {
		rhi::ResourcePtr made;
		Need(device.CreateCommittedResource(rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Persistent, a_bytes, a_heap, a_flags, a_name), made), a_name);
		return made;
	};
	const auto texture = [&](rhi::Format a_format, rhi::ResourceFlags a_flags, const rhi::ClearValue* a_clear, const char* a_name) {
		rhi::ResourcePtr made;
		Need(device.CreateCommittedResource(rhi::helpers::ResourceDesc::Tex2D(rhi::ContentLifetime::Persistent, a_format, rhi::HeapType::DeviceLocal, kSize, kSize, 1, 1, 1,
				 rhi::ResourceLayout::Undefined, a_clear, a_flags, a_name), made), a_name);
		return made;
	};
	auto table = buffer(256, rhi::HeapType::Upload, {}, "SmokeTable");
	auto arguments = buffer(256, rhi::HeapType::Upload, {}, "SmokeArguments");
	auto stats = buffer(256, rhi::HeapType::DeviceLocal, rhi::RF_AllowUnorderedAccess, "SmokeStats");
	auto input = texture(rhi::Format::R32G32B32A32_Float, {}, nullptr, "SmokeInput");
	auto history = texture(rhi::Format::R16G16B16A16_Float, rhi::RF_AllowUnorderedAccess, nullptr, "SmokeHistory");
	auto output = texture(rhi::Format::R16G16B16A16_Float, rhi::RF_AllowUnorderedAccess, nullptr, "SmokeOutput");
	rhi::ClearValue clear{};
	clear.format = rhi::Format::R8G8B8A8_UNorm;
	auto color = texture(rhi::Format::R8G8B8A8_UNorm, rhi::RF_AllowRenderTarget, &clear, "SmokeColor");

	const auto heap = [&](rhi::DescriptorHeapType a_type, uint32_t a_slots, bool a_visible) {
		rhi::DescriptorHeapDesc desc{};
		desc.type = a_type;
		desc.capacity = a_slots;
		desc.shaderVisible = a_visible;
		desc.debugName = "SmokeHeap";
		rhi::DescriptorHeapPtr made;
		Need(device.CreateDescriptorHeap(desc, made), "CreateDescriptorHeap");
		return made;
	};
	auto slots = heap(rhi::DescriptorHeapType::CbvSrvUav, 64, true), samplers = heap(rhi::DescriptorHeapType::Sampler, 4, true), targets = heap(rhi::DescriptorHeapType::RTV, 1, false);
	const auto srv = [&](uint32_t a_slot, rhi::ResourcePtr& a_resource, bool a_buffer) {
		rhi::SrvDesc desc{};
		desc.dimension = a_buffer ? rhi::SrvDim::Buffer : rhi::SrvDim::Texture2D;
		if (a_buffer) {
			desc.buffer = {};
			desc.buffer.numElements = 64;
		} else {
			desc.tex2D = {};
			desc.tex2D.mipLevels = 1;
		}
		Need(device.CreateShaderResourceView({ slots->GetHandle(), a_slot }, a_resource->GetHandle(), desc), "CreateShaderResourceView");
	};
	const auto uav = [&](uint32_t a_slot, rhi::ResourcePtr& a_resource, bool a_buffer) {
		rhi::UavDesc desc{};
		desc.dimension = a_buffer ? rhi::UavDim::Buffer : rhi::UavDim::Texture2D;
		if (a_buffer) {
			desc.buffer = {};
			desc.buffer.numElements = 64;
		} else {
			desc.texture2D = {};
		}
		Need(device.CreateUnorderedAccessView({ slots->GetHandle(), a_slot }, a_resource->GetHandle(), desc), "CreateUnorderedAccessView");
	};
	srv(Table, table, true);
	srv(Input, input, false);
	uav(History, history, false);
	uav(Output, output, false);
	srv(Stats, stats, true);
	uav(StatsUav, stats, true);
	srv(OutputView, output, false);
	Need(device.CreateSampler({ samplers->GetHandle(), 0 }, rhi::SamplerDesc{}), "CreateSampler");
	Need(device.CreateRenderTargetView({ targets->GetHandle(), 0 }, color->GetHandle(), {}), "CreateRenderTargetView");

	const auto write = [&](rhi::ResourcePtr& a_buffer, const std::vector<uint32_t>& a_words) {
		void* mapped = nullptr;
		a_buffer->Map(&mapped, 0, 256);
		std::memcpy(mapped, a_words.data(), a_words.size() * 4);
		a_buffer->Unmap(0, 256);
	};
	write(table, { Input, History, Output, Stats, OutputView });
	write(arguments, { 0, 0, 0 });

	rhi::CopyableFootprint inputPrint{}, outputPrint{}, colorPrint{};
	const auto inputInfo = device.GetCopyableFootprints(rhi::FootprintRangeDesc{ .texture = input->GetHandle() }, &inputPrint, 1);
	const auto outputInfo = device.GetCopyableFootprints(rhi::FootprintRangeDesc{ .texture = output->GetHandle() }, &outputPrint, 1);
	const auto colorInfo = device.GetCopyableFootprints(rhi::FootprintRangeDesc{ .texture = color->GetHandle() }, &colorPrint, 1);
	auto upload = buffer(inputInfo.totalBytes, rhi::HeapType::Upload, {}, "SmokeUpload");
	auto outputBack = buffer(outputInfo.totalBytes, rhi::HeapType::Readback, {}, "SmokeOutputBack");
	auto colorBack = buffer(colorInfo.totalBytes, rhi::HeapType::Readback, {}, "SmokeColorBack");
	{
		void* mapped = nullptr;
		upload->Map(&mapped, 0, inputInfo.totalBytes);
		for (uint32_t y = 0; y < kSize; ++y)
			for (uint32_t x = 0; x < kSize; ++x) {
				const float value[4]{ x / 256.0f, y / 256.0f, 0.125f, 1.0f / 16.0f };
				std::memcpy(static_cast<uint8_t*>(mapped) + inputPrint.offset + uint64_t(y) * inputPrint.rowPitch + x * 16, value, 16);
			}
		upload->Unmap(0, inputInfo.totalBytes);
	}

	auto queue = device.GetQueue(rhi::QueueKind::Graphics);
	const auto barrier = [](rhi::CommandList& a_list, rhi::ResourcePtr& a_texture, rhi::ResourceLayout a_from, rhi::ResourceLayout a_to, bool a_discard = false) {
		using enum rhi::ResourceAccessType;
		const auto access = [](rhi::ResourceLayout a_layout) {
			switch (a_layout) {
			case rhi::ResourceLayout::UnorderedAccess: return UnorderedAccess;
			case rhi::ResourceLayout::ShaderResource: return ShaderResource;
			case rhi::ResourceLayout::RenderTarget: return RenderTarget;
			case rhi::ResourceLayout::CopySource: return CopySource;
			case rhi::ResourceLayout::CopyDest: return CopyDest;
			default: return None;
			}
		};
		const rhi::TextureBarrier one{ .texture = a_texture->GetHandle(), .range = {},
			.beforeSync = a_from == rhi::ResourceLayout::Undefined ? rhi::ResourceSyncState::None : rhi::ResourceSyncState::All, .afterSync = rhi::ResourceSyncState::All,
			.beforeAccess = access(a_from), .afterAccess = access(a_to), .beforeLayout = a_from, .afterLayout = a_to, .discard = a_discard };
		a_list.Barriers(rhi::BarrierBatch{ .textures = { &one, 1 } });
	};
	const auto submit = [&](rhi::CommandList& a_list) {
		const rhi::CommandList lists[]{ a_list };
		Need(queue.Submit(lists, {}), "Submit");
		Need(device.WaitIdle(), "WaitIdle");
	};

	// The setup's list, which leaves the textures as the kept list finds them each time.
	rhi::CommandAllocatorPtr setupAllocator, allocator;
	rhi::CommandListPtr setup, kept;
	Need(device.CreateCommandAllocator(rhi::QueueKind::Graphics, setupAllocator), "CreateCommandAllocator");
	Need(device.CreateCommandAllocator(rhi::QueueKind::Graphics, allocator), "CreateCommandAllocator");
	Need(device.CreateCommandList(rhi::QueueKind::Graphics, setupAllocator.Get(), setup), "CreateCommandList");
	{
		using enum rhi::ResourceLayout;
		barrier(setup.Get(), input, Undefined, CopyDest);
		setup->CopyBufferToTexture(rhi::BufferTextureCopyFootprint{ .texture = input->GetHandle(), .buffer = upload->GetHandle(), .mip = 0, .arraySlice = 0, .footprint = inputPrint });
		barrier(setup.Get(), input, CopyDest, ShaderResource);
		barrier(setup.Get(), history, Undefined, UnorderedAccess, true);
		barrier(setup.Get(), output, Undefined, UnorderedAccess, true);
		barrier(setup.Get(), color, Undefined, RenderTarget, true);
		setup->SetDescriptorHeaps(slots->GetHandle(), samplers->GetHandle());
		Need(setup->EndChecked(), "End");
	}
	submit(setup.Get());

	Need(device.CreateCommandList(rhi::QueueKind::Graphics, allocator.Get(), kept), "CreateCommandList");
	const auto record = [&] {
		using enum rhi::ResourceLayout;
		auto& list = kept.Get();
		list.SetDescriptorHeaps(slots->GetHandle(), samplers->GetHandle());
		const uint32_t values[4]{ Table, std::bit_cast<uint32_t>(0.5f), 2, 0 };
		{
			Captured pass(list, "Smoke.Compute");
			Expect(pass.sink != nullptr, "the compute pass is recorded");
			list.BindLayout(layout->GetHandle());
			list.BindPipeline(accumulate->GetHandle());
			list.PushConstants(rhi::ShaderStage::Compute, 0, 0, 0, 4, values);
			list.ExecuteIndirect(signature->GetHandle(), arguments->GetHandle(), 0, {}, 0, 1);
			const rhi::GlobalBarrier between{ rhi::ResourceSyncState::ComputeShading, rhi::ResourceSyncState::ComputeShading, rhi::ResourceAccessType::UnorderedAccess,
				rhi::ResourceAccessType::UnorderedAccess };
			list.Barriers(rhi::BarrierBatch{ .globals = { &between, 1 } });
			list.BindPipeline(twice->GetHandle());
			list.ExecuteIndirect(signature->GetHandle(), arguments->GetHandle(), 0, {}, 0, 1);
		}
		barrier(list, output, UnorderedAccess, ShaderResource);
		{
			Captured pass(list, "Smoke.Draw");
			rhi::ColorAttachment attachment{};
			attachment.rtv = { targets->GetHandle(), 0 };
			attachment.loadOp = rhi::LoadOp::Clear;
			attachment.clear = clear;
			attachment.resource = color->GetHandle();
			list.BeginPass(rhi::PassBeginInfo{ .colors = { &attachment, 1 }, .width = kSize, .height = kSize, .debugName = "Smoke.Draw" });
			list.BindLayout(layout->GetHandle());
			list.BindPipeline(draw->GetHandle());
			list.PushConstants(rhi::ShaderStage::AllGraphics, 0, 0, 0, 4, values);
			const rhi::ScissorRect half{ 0, 0, kSize, kSize / 2 };
			list.SetScissors({ &half, 1 });
			list.Draw(3, 1, 0, 0);
			list.EndPass();
		}
		barrier(list, output, ShaderResource, CopySource);
		barrier(list, color, RenderTarget, CopySource);
		list.CopyTextureToBuffer(rhi::BufferTextureCopyFootprint{ .texture = output->GetHandle(), .buffer = outputBack->GetHandle(), .mip = 0, .arraySlice = 0, .footprint = outputPrint });
		list.CopyTextureToBuffer(rhi::BufferTextureCopyFootprint{ .texture = color->GetHandle(), .buffer = colorBack->GetHandle(), .mip = 0, .arraySlice = 0, .footprint = colorPrint });
		barrier(list, output, CopySource, UnorderedAccess);
		barrier(list, color, CopySource, RenderTarget);
		Need(list.EndChecked(), "End");
	};
	record();

	// The expected colour after each run with work: output = 2 * (2 * input + history), history = half of that before the doubling.
	const auto check = [&](uint32_t a_runs, const char* a_when) {
		void *out = nullptr, *shown = nullptr;
		outputBack->Map(&out, 0, outputInfo.totalBytes);
		colorBack->Map(&shown, 0, colorInfo.totalBytes);
		uint32_t wrong = 0;
		for (uint32_t y = 0; y < kSize; ++y)
			for (uint32_t x = 0; x < kSize; ++x) {
				const float in = x / 256.0f;
				float past = 0.0f, value = 0.0f;
				for (uint32_t run = 0; run < a_runs; ++run) {
					value = in * 2 + past;
					past = value * 0.5f;
				}
				value *= 2;
				const uint16_t half = *reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(out) + outputPrint.offset + uint64_t(y) * outputPrint.rowPitch + x * 8);
				const int exponent = (half >> 10) & 31;
				const float got = exponent ? std::ldexp(1.0f + (half & 1023) / 1024.0f, exponent - 15) : std::ldexp((half & 1023) / 1024.0f, -14);
				const float seen = (static_cast<const uint8_t*>(shown) + colorPrint.offset + uint64_t(y) * colorPrint.rowPitch)[x * 4] / 255.0f;
				const float want = y < kSize / 2 ? (std::min)(1.0f, value * 0.5f) : 0.0f;
				wrong += std::fabs(got - value) > 0.003f || std::fabs(seen - want) > 0.006f;
			}
		outputBack->Unmap(0, 0);
		colorBack->Unmap(0, 0);
		if (wrong) std::fprintf(stderr, "%s: %u texels are wrong\n", a_when, wrong);
		Expect(!wrong, a_when);
	};

	rhi::dx12::PassCaptureRequest request;
	request.folder = folder.string();
	request.passes = "Smoke.Compute;Smoke.Draw";
	static uint32_t s_shaders = 0;
	request.shader = [](const void*, size_t, const char*) { ++s_shaders; };
	std::error_code ignored;
	std::filesystem::remove_all(folder / "Smoke.Compute", ignored);
	std::filesystem::remove_all(folder / "Smoke.Draw", ignored);
	Expect(rhi::dx12::ArmPassCaptures(device, request), "the capture arms");
	submit(kept.Get());
	Expect(!std::filesystem::exists(folder / "Smoke.Compute"), "a pass without work is not dumped");
	Expect(rhi::dx12::PassCapturesPending(device), "the compute pass is still waited for");
	write(arguments, { kSize / 8, kSize / 8, 1 });
	submit(kept.Get());
	check(1, "the run that is dumped");
	submit(kept.Get());
	check(2, "the run after the dump");
	for (int i = 0; i < 200 && rhi::dx12::PassCapturesPending(device); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(20));
	std::printf("%s\n", rhi::dx12::DescribePassCaptures(device).c_str());
	Expect(!rhi::dx12::PassCapturesPending(device), "both passes are dumped");
	Expect(s_shaders == 4, "each shader is told once");
	for (const char* pass : { "Smoke.Compute", "Smoke.Draw" }) {
		std::ifstream file(folder / pass / "manifest.json", std::ios::binary);
		const std::string text((std::istreambuf_iterator<char>(file)), {});
		Expect(!text.empty(), "the manifest is written");
		Expect(text.find("\"errors\": []") != std::string::npos, "the dump has no errors");
	}

	// The list is recorded again over its pieces.
	allocator->Recycle();
	kept->Recycle(allocator.Get());
	record();
	submit(kept.Get());
	check(3, "the run after a new recording");

	Expect(DebugLayerErrors(native) == 0, "the debug layer is silent");
	std::printf("BasicRHID3D12PassCaptureSmoke: %s\n", g_failures ? "failed" : "success");
	return g_failures ? 1 : 0;
}
