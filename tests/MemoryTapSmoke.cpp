// The memory tap (rhi_memory_tap.h) on the backend named by the first argument (vulkan or d3d12). A heap with two buffers and a render-target texture placed in it,
// a list kept and submitted twice that barriers all three and reads one as indirect arguments. The tap must see the heap, the
// placements, the same recording at both submissions, the barriers, the indirect arguments and the frees. Then a list is reset and recorded
// again while the tap still holds what it submitted, which must not change.
#include "rhi.h"
#include "rhi_helpers.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

#if BASICRHI_ENABLE_D3D12
#include <d3dcompiler.h>
#endif

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>

namespace {
	bool Check(rhi::Result result, const char* operation) {
		if (rhi::IsOk(result)) return true;
		std::fprintf(stderr, "%s failed: %s\n", operation, rhi::ResultName(result));
		return false;
	}

	bool Expect(bool condition, const char* what) {
		if (!condition) std::fprintf(stderr, "expectation failed: %s\n", what);
		return condition;
	}

	std::vector<uint8_t> ReadBytes(const std::filesystem::path& path) {
		std::ifstream file(path, std::ios::binary | std::ios::ate);
		if (!file) {
			std::fprintf(stderr, "cannot open %s\n", path.string().c_str());
			return {};
		}
		std::vector<uint8_t> bytes(static_cast<size_t>(file.tellg()));
		file.seekg(0);
		file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		return bytes;
	}

	std::vector<uint8_t> LoadShader(bool d3d12) {
#if BASICRHI_ENABLE_D3D12
		if (d3d12) {
			constexpr char source[] = "[numthreads(1, 1, 1)] void CSMain() {}";
			ID3DBlob* code = nullptr;
			if (FAILED(D3DCompile(source, sizeof(source) - 1, "MemoryTapSmoke", nullptr, nullptr, "CSMain", "cs_5_1", 0, 0, &code, nullptr))) return {};
			const auto* bytes = static_cast<const uint8_t*>(code->GetBufferPointer());
			std::vector<uint8_t> shader(bytes, bytes + code->GetBufferSize());
			code->Release();
			return shader;
		}
#endif
		(void)d3d12;
		return ReadBytes(std::filesystem::path(BASICRHI_MEMORY_TAP_SPIRV_DIR) / "CSMain.spv");
	}

	uint64_t Id(const rhi::ResourcePtr& resource) {
		const rhi::ResourceHandle handle = resource->GetHandle();
		return rhi::MemoryObjectId(handle.index, handle.generation);
	}

	// Everything the tap is told. It holds references to the recordings, as a ledger does, and copies the rest.
	class Recorder final : public rhi::MemoryTap {
	public:
		struct Submission {
			rhi::QueueKind queue = rhi::QueueKind::Graphics;
			uint64_t point = 0, seq = 0;
			std::string backend;
			std::vector<rhi::MemoryRecordingRef> lists;
		};
		struct Placement {
			rhi::MemoryPlacement placement;
			std::string name;
		};

		std::mutex mutex;
		std::vector<rhi::MemorySpace> spaces;
		std::vector<std::string> spaceBackends;
		std::vector<uint64_t> spacesFreed;
		std::vector<Placement> placements;
		std::vector<uint64_t> freed;
		std::vector<Submission> submissions;
		uint32_t reports = 0;

		void SpaceCreated(const rhi::MemorySpace& space) noexcept override {
			try {
				const std::lock_guard lock(mutex);
				spaces.push_back(space);
				spaceBackends.emplace_back(space.backend ? space.backend : "");
			} catch (...) {
			}
		}
		void SpaceFreed(uint64_t space, const rhi::MemoryProgress&) noexcept override {
			try {
				const std::lock_guard lock(mutex);
				spacesFreed.push_back(space);
			} catch (...) {
			}
		}
		void AllocatorRange(uint64_t, uint64_t, uint64_t, bool, const rhi::MemoryProgress&) noexcept override {}
		void Placed(const rhi::MemoryPlacement& placement) noexcept override {
			try {
				const std::lock_guard lock(mutex);
				placements.push_back({ placement, placement.name ? placement.name : "" });
			} catch (...) {
			}
		}
		void Freed(uint64_t object, const rhi::MemoryProgress&) noexcept override {
			try {
				const std::lock_guard lock(mutex);
				freed.push_back(object);
			} catch (...) {
			}
		}
		void Renamed(uint64_t, const char*) noexcept override {}
		void Submitted(const rhi::MemorySubmission& submission) noexcept override {
			try {
				Submission copy;
				copy.queue = submission.queue;
				copy.point = submission.point;
				copy.seq = submission.seq;
				copy.backend = submission.backend ? submission.backend : "";
				copy.lists.assign(submission.lists.begin(), submission.lists.end());
				const std::lock_guard lock(mutex);
				submissions.push_back(std::move(copy));
			} catch (...) {
			}
		}
		void Report(const rhi::MemoryReport&) noexcept override {
			const std::lock_guard lock(mutex);
			++reports;
		}

		const Placement* FindPlacement(uint64_t object) const {
			for (const auto& placed : placements)
				if (placed.placement.object == object) return &placed;
			return nullptr;
		}
	};

	const rhi::MemoryUse* FindUse(const rhi::MemoryRecording& list, uint64_t object, rhi::MemoryUseKind kind) {
		for (const auto& use : list.uses)
			if (use.object == object && use.kind == kind) return &use;
		return nullptr;
	}

	bool Contains(const std::vector<uint64_t>& ids, uint64_t id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); }

	constexpr uint64_t kHeapBytes = 4ull << 20;
	constexpr uint64_t kTextureOffset = 0;
	constexpr uint64_t kBufferOffset = 1ull << 20;
	constexpr uint64_t kArgumentsOffset = 2ull << 20;
	constexpr uint64_t kBufferBytes = 64ull << 10;

	bool Run(rhi::Device& device, Recorder& tap, const char* backend) {
		const std::vector<uint8_t> shader = LoadShader(std::strcmp(backend, "d3d12") == 0);
		if (!Expect(!shader.empty(), "the compute shader loads")) return false;

		rhi::HeapDesc heapDesc{};
		heapDesc.sizeBytes = kHeapBytes;
		heapDesc.memory = rhi::HeapType::DeviceLocal;
		heapDesc.debugName = "MemoryTapSmoke heap";
		rhi::HeapPtr heap;
		if (!Check(device.CreateHeap(heapDesc, heap), "CreateHeap")) return false;
		const rhi::HeapHandle heapHandle = heap->GetHandle();
		const uint64_t spaceId = rhi::MemorySpaceId(heapHandle.index, heapHandle.generation);

		const auto textureDesc = rhi::helpers::ResourceDesc::Tex2D(rhi::ContentLifetime::Transient, rhi::Format::R8G8B8A8_UNorm, rhi::HeapType::DeviceLocal, 64, 64,
			1, 1, 1, rhi::ResourceLayout::Undefined, nullptr, rhi::RF_AllowRenderTarget, "MemoryTapSmoke target");
		const auto bufferDesc = rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, kBufferBytes, rhi::HeapType::DeviceLocal, rhi::RF_None,
			"MemoryTapSmoke buffer");
		const auto argumentsDesc = rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, kBufferBytes, rhi::HeapType::DeviceLocal, rhi::RF_None,
			"MemoryTapSmoke arguments");
		const auto uploadDesc = rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, 256, rhi::HeapType::Upload, rhi::RF_None,
			"MemoryTapSmoke upload");
		rhi::ResourcePtr texture, buffer, arguments, upload;
		if (!Check(device.CreatePlacedResource(heapHandle, kTextureOffset, textureDesc, texture), "CreatePlacedResource texture") ||
			!Check(device.CreatePlacedResource(heapHandle, kBufferOffset, bufferDesc, buffer), "CreatePlacedResource buffer") ||
			!Check(device.CreatePlacedResource(heapHandle, kArgumentsOffset, argumentsDesc, arguments), "CreatePlacedResource arguments") ||
			!Check(device.CreateCommittedResource(uploadDesc, upload), "CreateCommittedResource upload")) {
			return false;
		}
		const uint64_t textureId = Id(texture), bufferId = Id(buffer), argumentsId = Id(arguments), uploadId = Id(upload);

		void* mapped = nullptr;
		upload->Map(&mapped, 0, 12);
		if (!Expect(mapped != nullptr, "the upload buffer maps")) return false;
		const uint32_t groups[3] = { 1, 1, 1 };
		std::memcpy(mapped, groups, sizeof(groups));
		upload->Unmap(0, 12);

		rhi::PipelineLayoutPtr layout;
		if (!Check(device.CreatePipelineLayout(rhi::PipelineLayoutDesc{ .ranges = {}, .pushConstants = {}, .staticSamplers = {}, .flags = rhi::PF_None }, layout),
				"CreatePipelineLayout")) {
			return false;
		}
		rhi::SubobjLayout subobjLayout{ layout->GetHandle() };
		rhi::SubobjShader compute{ rhi::ShaderStage::Compute, rhi::ShaderBinary{ shader.data(), static_cast<uint32_t>(shader.size()) }, "CSMain" };
		const rhi::PipelineStreamItem items[] = { rhi::Make(subobjLayout), rhi::Make(compute) };
		rhi::PipelinePtr pipeline;
		if (!Check(device.CreatePipeline(items, static_cast<uint32_t>(std::size(items)), pipeline), "CreatePipeline")) return false;
		rhi::IndirectArg dispatchArg{};
		dispatchArg.kind = rhi::IndirectArgKind::Dispatch;
		rhi::CommandSignatureDesc signatureDesc{};
		signatureDesc.args = { &dispatchArg, 1 };
		signatureDesc.byteStride = 12;
		rhi::CommandSignaturePtr signature;
		if (!Check(device.CreateCommandSignature(signatureDesc, layout->GetHandle(), signature), "CreateCommandSignature")) return false;

		auto queue = device.GetQueue(rhi::QueueKind::Graphics);
		rhi::CommandAllocatorPtr commandAllocator, setupAllocator;  // each has one open list, as D3D12 asks
		rhi::CommandListPtr setup, kept;
		if (!Check(device.CreateCommandAllocator(rhi::QueueKind::Graphics, commandAllocator), "CreateCommandAllocator") ||
			!Check(device.CreateCommandAllocator(rhi::QueueKind::Graphics, setupAllocator), "CreateCommandAllocator setup") ||
			!Check(device.CreateCommandList(rhi::QueueKind::Graphics, setupAllocator.Get(), setup), "CreateCommandList setup") ||
			!Check(device.CreateCommandList(rhi::QueueKind::Graphics, commandAllocator.Get(), kept), "CreateCommandList kept")) {
			return false;
		}

		// The arguments: copied in from the upload buffer.
		rhi::BufferBarrier toCopyDest{
			.buffer = arguments->GetHandle(),
			.beforeSync = rhi::ResourceSyncState::None, .afterSync = rhi::ResourceSyncState::Copy,
			.beforeAccess = rhi::ResourceAccessType::None, .afterAccess = rhi::ResourceAccessType::CopyDest,
		};
		setup->Barriers(rhi::BarrierBatch{ .buffers = { &toCopyDest, 1 } });
		setup->CopyBufferRegion(arguments->GetHandle(), 0, upload->GetHandle(), 0, 12);
		setup->End();
		{
			const rhi::CommandList lists[] = { setup.Get() };
			if (!Check(queue.Submit(lists, {}), "Submit setup") || !Check(device.WaitIdle(), "WaitIdle setup")) return false;
		}

		// The kept list: recorded once, submitted twice.
		kept->SetName("MemoryTapSmoke kept");
		rhi::TextureBarrier toTarget{};
		toTarget.texture = texture->GetHandle();
		toTarget.beforeSync = rhi::ResourceSyncState::None;
		toTarget.afterSync = rhi::ResourceSyncState::RenderTarget;
		toTarget.beforeAccess = rhi::ResourceAccessType::None;
		toTarget.afterAccess = rhi::ResourceAccessType::RenderTarget;
		toTarget.beforeLayout = rhi::ResourceLayout::Undefined;
		toTarget.afterLayout = rhi::ResourceLayout::RenderTarget;
		toTarget.discard = true;
		rhi::BufferBarrier buffers[2]{};
		buffers[0].buffer = buffer->GetHandle();
		buffers[0].beforeSync = rhi::ResourceSyncState::None;
		buffers[0].afterSync = rhi::ResourceSyncState::ComputeShading;
		buffers[0].beforeAccess = rhi::ResourceAccessType::None;
		buffers[0].afterAccess = rhi::ResourceAccessType::UnorderedAccess;
		buffers[1].buffer = arguments->GetHandle();
		buffers[1].beforeSync = rhi::ResourceSyncState::Copy;
		buffers[1].afterSync = rhi::ResourceSyncState::ExecuteIndirect;
		buffers[1].beforeAccess = rhi::ResourceAccessType::CopyDest;
		buffers[1].afterAccess = rhi::ResourceAccessType::IndirectArgument;
		kept->Barriers(rhi::BarrierBatch{ .textures = { &toTarget, 1 }, .buffers = { buffers, 2 } });
		kept->BindLayout(layout->GetHandle());
		kept->BindPipeline(pipeline->GetHandle());
		kept->ExecuteIndirect(signature->GetHandle(), arguments->GetHandle(), 0, {}, 0, 1);
		kept->End();
		for (int pass = 0; pass < 2; ++pass) {
			const rhi::CommandList lists[] = { kept.Get() };
			if (!Check(queue.Submit(lists, {}), "Submit kept") || !Check(device.WaitIdle(), "WaitIdle kept")) return false;
		}

		// The list is recorded again while the tap holds its recording, and touches the buffer only.
		commandAllocator->Recycle();
		kept->Recycle(commandAllocator.Get());
		kept->Barriers(rhi::BarrierBatch{ .buffers = { buffers, 1 } });
		kept->End();
		{
			const rhi::CommandList lists[] = { kept.Get() };
			if (!Check(queue.Submit(lists, {}), "Submit again") || !Check(device.WaitIdle(), "WaitIdle again")) return false;
		}

		bool ok = true;
		{
			const std::lock_guard lock(tap.mutex);
			const rhi::MemorySpace* space = nullptr;
			for (size_t index = 0; index < tap.spaces.size(); ++index)
				if (tap.spaces[index].space == spaceId) {
					space = &tap.spaces[index];
					ok = Expect(tap.spaceBackends[index] == backend, "the space names its backend") && ok;
				}
			ok = Expect(space && space->size == kHeapBytes && space->kinds != 0, "the heap is reported as a space") && ok;

			const auto* placedTexture = tap.FindPlacement(textureId);
			const auto* placedBuffer = tap.FindPlacement(bufferId);
			const auto* placedArguments = tap.FindPlacement(argumentsId);
			const auto* placedUpload = tap.FindPlacement(uploadId);
			ok = Expect(placedTexture && placedTexture->placement.space == spaceId && placedTexture->placement.offset == kTextureOffset &&
					placedTexture->placement.kind == rhi::MemoryObjectKind::TargetTexture && placedTexture->placement.size > 0,
					"the texture is placed in the heap as a target") && ok;
			ok = Expect(placedBuffer && placedBuffer->placement.space == spaceId && placedBuffer->placement.offset == kBufferOffset &&
					placedBuffer->placement.kind == rhi::MemoryObjectKind::Buffer && placedBuffer->placement.size >= kBufferBytes,
					"the buffer is placed in the heap") && ok;
			ok = Expect(placedArguments && placedArguments->placement.space == spaceId && placedArguments->placement.offset == kArgumentsOffset,
					"the arguments are placed in the heap") && ok;
			ok = Expect(placedArguments && placedArguments->name == "MemoryTapSmoke arguments", "a placement carries its name") && ok;
			ok = Expect(placedUpload && placedUpload->placement.space == 0, "a committed buffer has memory of its own") && ok;

			std::vector<rhi::MemoryRecording*> keptLists;
			for (const auto& submission : tap.submissions) {
				ok = Expect(submission.backend == backend && submission.seq != 0, "a submission names its backend and number") && ok;
				for (const auto& list : submission.lists)
					if (list && list->name == "MemoryTapSmoke kept") keptLists.push_back(list.get());
			}
			if (!Expect(keptLists.size() == 3, "the kept list is reported at every submission")) return false;
			rhi::MemoryRecording& first = *keptLists[0];
			rhi::MemoryRecording& again = *keptLists[2];
			ok = Expect(keptLists[0] == keptLists[1] && first.number != 0, "both submissions of the kept list carry the same recording") && ok;
			const auto& objects = first.SortObjects();
			ok = Expect(objects.size() == 3 && Contains(objects, textureId) && Contains(objects, bufferId) && Contains(objects, argumentsId),
					"the recording has the three resources, once each") && ok;
			ok = Expect(&again != &first && again.number != first.number && again.SortObjects() == std::vector<uint64_t>{ bufferId },
					"the list recorded again has a recording of its own") && ok;

			const rhi::MemoryUse* textureBarrier = FindUse(first, textureId, rhi::MemoryUseKind::Barrier);
			const rhi::MemoryUse* bufferBarrier = FindUse(first, bufferId, rhi::MemoryUseKind::Barrier);
			const rhi::MemoryUse* argumentsBarrier = FindUse(first, argumentsId, rhi::MemoryUseKind::Barrier);
			const uint8_t targetFlags = rhi::MemoryUseTexture | rhi::MemoryUseTarget | rhi::MemoryUseDiscard;
			ok = Expect(textureBarrier && (textureBarrier->flags & targetFlags) == targetFlags, "the texture barrier discards a target") && ok;
			ok = Expect(bufferBarrier && (bufferBarrier->flags & rhi::MemoryUseNoAccessBefore) != 0,
					"the buffer barrier is from no access") && ok;
			ok = Expect(argumentsBarrier && (argumentsBarrier->flags & rhi::MemoryUseNoAccessBefore) == 0, "the arguments barrier follows the copy") && ok;
			ok = Expect(textureBarrier && bufferBarrier && argumentsBarrier && textureBarrier->call != 0 && textureBarrier->call == bufferBarrier->call &&
					bufferBarrier->call == argumentsBarrier->call, "one barrier call's barriers share its number") && ok;
			ok = Expect(FindUse(first, argumentsId, rhi::MemoryUseKind::IndirectArguments) != nullptr, "the dispatch uses the arguments") && ok;
			ok = Expect(first.reads.size() == 1 && first.reads[0].object == argumentsId && first.reads[0].offset == 0 && first.reads[0].size == 12 &&
					first.reads[0].maxCount == 1, "the indirect arguments are the first 12 bytes") && ok;
		}

		kept.Reset();
		setup.Reset();
		texture.Reset();
		buffer.Reset();
		arguments.Reset();
		upload.Reset();
		heap.Reset();
		{
			const std::lock_guard lock(tap.mutex);
			ok = Expect(Contains(tap.freed, textureId) && Contains(tap.freed, bufferId) && Contains(tap.freed, argumentsId) && Contains(tap.freed, uploadId),
					"every resource is reported freed") && ok;
			ok = Expect(Contains(tap.spacesFreed, spaceId), "the heap is reported freed") && ok;
			ok = Expect(tap.reports == 0, "no report without a fault") && ok;
		}
		return ok;
	}
}

int main(int argc, char** argv) {
	const char* const backend = argc > 1 ? argv[1] : "vulkan";
	const bool d3d12 = std::strcmp(backend, "d3d12") == 0;
	Recorder tap;
	rhi::SetMemoryTap(&tap, rhi::MemoryTapLevel::Stream);
	bool ok = false;
	{
		rhi::DeviceCreateInfo createInfo{};
		createInfo.backend = d3d12 ? rhi::Backend::D3D12 : rhi::Backend::Vulkan;
		createInfo.enableDebug = true;
		rhi::DevicePtr device;
		if (!Check(d3d12 ? rhi::CreateD3D12Device(createInfo, device) : rhi::CreateVulkanDevice(createInfo, device), "create device")) {
			rhi::SetMemoryTap(nullptr, rhi::MemoryTapLevel::Off);
			return 1;
		}
		ok = Run(device.Get(), tap, backend);
		device->CheckDebugMessages();
	}
	rhi::SetMemoryTap(nullptr, rhi::MemoryTapLevel::Off);
	if (!ok) return 1;
	std::printf("BasicRHIMemoryTapSmoke (%s): success\n", backend);
	return 0;
}
