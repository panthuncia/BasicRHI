// A barrier to or from the DRAW sync scope covers the whole graphics pipeline on Vulkan, as D3D12_BARRIER_SYNC_DRAW does.
// RenderSyncFromAccess gives that scope to a graphics pass that reads one resource in several ways, such as an index buffer that its
// vertex shader also reads. The expected stages come from the Vulkan specification: index reads happen at VERTEX_INPUT, shader reads at
// the shader stages, and a barrier only makes an access available or visible at the stages it names.
// Makes a Vulkan device and records barriers of one buffer; nothing is submitted.
// Exit codes: 0 pass, 1 the bug is there, 2 a control or the setup failed, 77 no Vulkan device.
#include "rhi.h"
#include "rhi_helpers.h"
#include "rhi_interop_vulkan.h"

#include <cstdint>
#include <cstdio>

namespace {
	constexpr int kPass = 0;
	constexpr int kBug = 1;
	constexpr int kBroken = 2;
	constexpr int kSkip = 77;

	int Broken(const char* what) {
		std::printf("CONTROL failed: %s\n", what);
		return kBroken;
	}

	// Stands in for the device's vkCmdPipelineBarrier, which the backend's barriers go through, and keeps the last call's stages.
	struct StageTrace {
		static inline PFN_vkCmdPipelineBarrier real = nullptr;
		static inline uint32_t calls = 0;
		static inline VkPipelineStageFlags from = 0;
		static inline VkPipelineStageFlags to = 0;
		static VKAPI_ATTR void VKAPI_CALL Barrier(VkCommandBuffer commands, VkPipelineStageFlags a_from, VkPipelineStageFlags a_to, VkDependencyFlags flags,
			uint32_t memoryCount, const VkMemoryBarrier* memory, uint32_t bufferCount, const VkBufferMemoryBarrier* buffers,
			uint32_t imageCount, const VkImageMemoryBarrier* images) {
			++calls;
			from = a_from;
			to = a_to;
			real(commands, a_from, a_to, flags, memoryCount, memory, bufferCount, buffers, imageCount, images);
		}
		StageTrace() {
			real = vkCmdPipelineBarrier;
			vkCmdPipelineBarrier = &Barrier;
		}
		~StageTrace() { vkCmdPipelineBarrier = real; }
	};

	// Index fetch, vertex shader and pixel shader, named one by one or by an aggregate stage.
	bool CoversIndexAndShaderReads(VkPipelineStageFlags stages) {
		constexpr VkPipelineStageFlags kAggregates = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
		constexpr VkPipelineStageFlags kStages =
			VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
		return (stages & kAggregates) != 0 || (stages & kStages) == kStages;
	}

	int Run(rhi::Device device) {
		rhi::ResourcePtr buffer;
		if (rhi::Failed(device.CreateCommittedResource(rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, 256, rhi::HeapType::DeviceLocal,
				rhi::RF_AllowUnorderedAccess, "Draw barrier stages"), buffer)))
			return Broken("the buffer");
		rhi::CommandAllocatorPtr allocator;
		rhi::CommandListPtr list;
		if (rhi::Failed(device.CreateCommandAllocator(rhi::QueueKind::Graphics, allocator)) ||
			rhi::Failed(device.CreateCommandList(rhi::QueueKind::Graphics, allocator.Get(), list)))
			return Broken("the command list");

		const StageTrace trace;
		const auto record = [&](rhi::ResourceSyncState beforeSync, rhi::ResourceAccessType beforeAccess, rhi::ResourceSyncState afterSync,
								rhi::ResourceAccessType afterAccess) {
			rhi::BufferBarrier barrier{
				.buffer = buffer->GetHandle(),
				.beforeSync = beforeSync, .afterSync = afterSync,
				.beforeAccess = beforeAccess, .afterAccess = afterAccess,
			};
			const uint32_t before = StageTrace::calls;
			list->Barriers(rhi::BarrierBatch{ .buffers = { &barrier, 1 } });
			return StageTrace::calls == before + 1;
		};

		constexpr auto kWriteSync = rhi::ResourceSyncState::ComputeShading;
		constexpr auto kWrite = rhi::ResourceAccessType::UnorderedAccess;

		// One kind of access: the shader stages.
		const auto shaderRead = rhi::ResourceAccessType::ShaderResource;
		if (!record(kWriteSync, kWrite, rhi::RenderSyncFromAccess(shaderRead), shaderRead)) return Broken("a barrier records one vkCmdPipelineBarrier");
		if ((StageTrace::from & (VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT)) == 0 ||
			!CoversIndexAndShaderReads(StageTrace::to))
			return Broken("a compute write to a graphics pass's shader read names both");
		std::printf("CONTROL ok\n");

		// Two kinds: the DRAW scope, after the write and before the next one.
		const auto drawRead = rhi::ResourceAccessType::IndexBuffer | rhi::ResourceAccessType::ShaderResource;
		const auto drawSync = rhi::RenderSyncFromAccess(drawRead);
		if (!record(kWriteSync, kWrite, drawSync, drawRead)) return Broken("the barrier to the draw records");
		const VkPipelineStageFlags to = StageTrace::to;
		if (!record(drawSync, drawRead, kWriteSync, kWrite)) return Broken("the barrier from the draw records");
		const VkPipelineStageFlags from = StageTrace::from;
		list->End();

		if (!CoversIndexAndShaderReads(to) || !CoversIndexAndShaderReads(from)) {
			std::printf("BUG parity-1: expected the vertex input, vertex and fragment stages (0x%x) after and before the draw, got 0x%x and 0x%x\n",
				static_cast<unsigned>(VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT),
				static_cast<unsigned>(to), static_cast<unsigned>(from));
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
