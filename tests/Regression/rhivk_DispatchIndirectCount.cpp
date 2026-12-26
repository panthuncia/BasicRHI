// Review 2026-12-26, area rhivk, finding F8: ExecuteIndirect with a dispatch-only command signature.
// GPU: three queries around a handful of one-thread dispatches of an empty shader. Every argument record is valid.
// ExecuteIndirect runs min(count buffer's value, maxCommandCount) commands (D3D12's ExecuteIndirect, and what the Vulkan backend does
// for draws). The number that ran is read as compute shader invocations: a group has one thread, a record one group.
// Exit codes: 0 pass, 1 the bug is there, 2 a control or the setup failed, 77 no device or no pipeline statistics.
#include "rhi.h"
#include "rhi_helpers.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <vector>

namespace {
	constexpr int kPass = 0;
	constexpr int kBug = 1;
	constexpr int kBroken = 2;
	constexpr int kSkip = 77;

	constexpr uint32_t kRecords = 4;
	constexpr uint32_t kRecordBytes = 12;
	constexpr uint64_t kZeroCountOffset = 64;
	constexpr uint64_t kThreeCountOffset = 68;
	constexpr uint64_t kArgumentBytes = 256;

	int Broken(const char* what) {
		std::printf("CONTROL failed: %s\n", what);
		return kBroken;
	}

	std::vector<uint8_t> ReadBytes(const std::filesystem::path& path) {
		std::ifstream file(path, std::ios::binary | std::ios::ate);
		if (!file) return {};
		std::vector<uint8_t> bytes(static_cast<size_t>(file.tellg()));
		file.seekg(0);
		file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		return bytes;
	}

	rhi::helpers::ResourceDesc BufferDesc(uint64_t bytes, rhi::HeapType heapType) {
		return rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, bytes, heapType, rhi::RF_None, "Regression_rhivk dispatch buffer");
	}

	int Run(rhi::Device& device) {
		rhi::QueryPoolDesc queryDesc{};
		queryDesc.type = rhi::QueryType::PipelineStatistics;
		queryDesc.count = 3;
		queryDesc.statsMask = rhi::PS_CSInvocations;
		queryDesc.requireAllStats = true;
		rhi::QueryPoolPtr queries;
		if (rhi::Failed(device.CreateQueryPool(queryDesc, queries))) {
			std::printf("no compute invocation statistics, skipped\n");
			return kSkip;
		}

		const std::vector<uint8_t> shader = ReadBytes(std::filesystem::path(REGRESSION_RHIVK_SPIRV_DIR) / "CSMain.spv");
		if (shader.empty()) return Broken("the compute shader loads");
		rhi::PipelineLayoutPtr layout;
		if (rhi::Failed(device.CreatePipelineLayout(rhi::PipelineLayoutDesc{ .ranges = {}, .pushConstants = {}, .staticSamplers = {}, .flags = rhi::PF_None }, layout)))
			return Broken("CreatePipelineLayout");
		rhi::SubobjLayout subobjLayout{ layout->GetHandle() };
		rhi::SubobjShader compute{ rhi::ShaderStage::Compute, rhi::ShaderBinary{ shader.data(), static_cast<uint32_t>(shader.size()) }, "CSMain" };
		const rhi::PipelineStreamItem items[] = { rhi::Make(subobjLayout), rhi::Make(compute) };
		rhi::PipelinePtr pipeline;
		if (rhi::Failed(device.CreatePipeline(items, static_cast<uint32_t>(std::size(items)), pipeline))) return Broken("CreatePipeline");
		rhi::IndirectArg dispatchArg{};
		dispatchArg.kind = rhi::IndirectArgKind::Dispatch;
		rhi::CommandSignatureDesc signatureDesc{};
		signatureDesc.args = { &dispatchArg, 1 };
		signatureDesc.byteStride = kRecordBytes;
		rhi::CommandSignaturePtr signature;
		if (rhi::Failed(device.CreateCommandSignature(signatureDesc, layout->GetHandle(), signature))) return Broken("CreateCommandSignature");

		rhi::ResourcePtr upload, arguments, readback;
		if (rhi::Failed(device.CreateCommittedResource(BufferDesc(kArgumentBytes, rhi::HeapType::Upload), upload)) ||
			rhi::Failed(device.CreateCommittedResource(BufferDesc(kArgumentBytes, rhi::HeapType::DeviceLocal), arguments)) ||
			rhi::Failed(device.CreateCommittedResource(BufferDesc(kArgumentBytes, rhi::HeapType::Readback), readback)))
			return Broken("the buffers");
		void* mapped = nullptr;
		upload->Map(&mapped, 0, kArgumentBytes);
		if (!mapped) return Broken("the upload buffer maps");
		std::memset(mapped, 0, kArgumentBytes);
		auto* words = static_cast<uint32_t*>(mapped);
		for (uint32_t i = 0; i < kRecords * 3; ++i) words[i] = 1;  // four records of 1 x 1 x 1 groups
		words[kZeroCountOffset / 4] = 0;
		words[kThreeCountOffset / 4] = 3;
		upload->Unmap(0, kArgumentBytes);

		rhi::CommandAllocatorPtr allocator;
		rhi::CommandListPtr list;
		if (rhi::Failed(device.CreateCommandAllocator(rhi::QueueKind::Graphics, allocator)) ||
			rhi::Failed(device.CreateCommandList(rhi::QueueKind::Graphics, allocator.Get(), list)))
			return Broken("the command list");
		rhi::BufferBarrier barrier{
			.buffer = arguments->GetHandle(),
			.beforeSync = rhi::ResourceSyncState::None, .afterSync = rhi::ResourceSyncState::Copy,
			.beforeAccess = rhi::ResourceAccessType::None, .afterAccess = rhi::ResourceAccessType::CopyDest,
		};
		list->Barriers(rhi::BarrierBatch{ .buffers = { &barrier, 1 } });
		list->CopyBufferRegion(arguments->GetHandle(), 0, upload->GetHandle(), 0, kArgumentBytes);
		barrier.beforeSync = rhi::ResourceSyncState::Copy;
		barrier.afterSync = rhi::ResourceSyncState::ExecuteIndirect;
		barrier.beforeAccess = rhi::ResourceAccessType::CopyDest;
		barrier.afterAccess = rhi::ResourceAccessType::IndirectArgument;
		list->Barriers(rhi::BarrierBatch{ .buffers = { &barrier, 1 } });

		const rhi::QueryPoolHandle pool = queries->GetHandle();
		list->ResetQueries(pool, 0, 3);
		list->BindLayout(layout->GetHandle());
		list->BindPipeline(pipeline->GetHandle());
		list->BeginQuery(pool, 0);
		list->Dispatch(3, 1, 1);
		list->EndQuery(pool, 0);
		list->BeginQuery(pool, 1);
		list->ExecuteIndirect(signature->GetHandle(), arguments->GetHandle(), 0, arguments->GetHandle(), kZeroCountOffset, kRecords);
		list->EndQuery(pool, 1);
		list->BeginQuery(pool, 2);
		list->ExecuteIndirect(signature->GetHandle(), arguments->GetHandle(), 0, arguments->GetHandle(), kThreeCountOffset, kRecords);
		list->EndQuery(pool, 2);
		list->ResolveQueryData(pool, 0, 3, readback->GetHandle(), 0);
		list->End();
		auto queue = device.GetQueue(rhi::QueueKind::Graphics);
		const rhi::CommandList lists[] = { list.Get() };
		if (rhi::Failed(queue.Submit(lists, {})) || rhi::Failed(device.WaitIdle())) return Broken("the submission");

		readback->Map(&mapped, 0, 3 * sizeof(uint64_t));
		if (!mapped) return Broken("the readback buffer maps");
		uint64_t invocations[3]{};
		std::memcpy(invocations, mapped, sizeof(invocations));
		readback->Unmap(0, 0);
		if (invocations[0] != 3) return Broken("a direct dispatch of three groups counts three invocations");
		std::printf("CONTROL ok\n");
		if (invocations[1] != 0 || invocations[2] != 3) {
			std::printf("BUG F8: expected 0 and 3 dispatches for counts 0 and 3 (at most 4), got %llu and %llu\n",
				static_cast<unsigned long long>(invocations[1]), static_cast<unsigned long long>(invocations[2]));
			return kBug;
		}
		return kPass;
	}
}

int main() {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	rhi::DeviceCreateInfo createInfo{};
	createInfo.backend = rhi::Backend::Vulkan;
	rhi::DevicePtr device;
	const rhi::Result created = rhi::CreateVulkanDevice(createInfo, device);
	if (rhi::Failed(created)) {
		std::printf("no Vulkan device (%s), skipped\n", rhi::ResultName(created));
		return kSkip;
	}
	return Run(device.Get());
}
