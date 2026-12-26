// Review 2026-12-26, area rhivk: the allocator (rhi_allocator.cpp) and the Vulkan resource size queries it relies on.
// One finding per run, named by the first argument: F2, F3, F4, F5, F6, F7, F11 or F12.
// GPU: a Vulkan device is made, and at most a few MiB of heaps and buffers. Nothing is recorded or submitted.
// Exit codes: 0 pass, 1 the bug is there, 2 a control or the setup failed, 77 skipped (no device, or no such format).
#include "rhi.h"
#include "rhi_allocator.h"
#include "rhi_helpers.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <mutex>
#include <string>

#include <Windows.h>
#include <malloc.h>

namespace {
	using rhi::ma::AllocationPtr;

	constexpr int kPass = 0;
	constexpr int kBug = 1;
	constexpr int kBroken = 2;
	constexpr int kSkip = 77;

	// Leaves without destructors: after a bug the allocator's bookkeeping is damaged, and freeing through it proves nothing more.
	[[noreturn]] void Leave(int code) {
		std::fflush(stdout);
		std::fflush(stderr);
		std::_Exit(code);
	}

	int Broken(const char* what) {
		std::printf("CONTROL failed: %s\n", what);
		return kBroken;
	}

	// ---- A device whose creation calls are recorded: a copy of the real vtable with a few entries replaced ----
	const rhi::DeviceVTable* g_real = nullptr;
	rhi::DeviceVTable g_recording{};
	uint32_t g_creations = 0;
	rhi::HeapType g_committedHeapType = rhi::HeapType::DeviceLocal;
	uint32_t g_sizeQueries = 0;
	rhi::Result g_sizeQueryResult = rhi::Result::Ok;

	rhi::Result RecordCommitted(rhi::Device* device, const rhi::ResourceDesc& desc, rhi::ResourcePtr& out) noexcept {
		++g_creations;
		g_committedHeapType = desc.heapType;
		return g_real->createCommittedResource(device, desc, out);
	}
	rhi::Result RefuseCommitted(rhi::Device*, const rhi::ResourceDesc&, rhi::ResourcePtr& out) noexcept {
		++g_creations;
		out.Reset();
		return rhi::Result::Unsupported;
	}
	rhi::Result RefusePlaced(rhi::Device*, rhi::HeapHandle, uint64_t, const rhi::ResourceDesc&, rhi::ResourcePtr& out) noexcept {
		++g_creations;
		out.Reset();
		return rhi::Result::Unsupported;
	}
	rhi::Result RefuseHeap(const rhi::Device*, const rhi::HeapDesc&, rhi::HeapPtr& out) noexcept {
		++g_creations;
		out.Reset();
		return rhi::Result::Unsupported;
	}
	// The real query. The caller's struct starts with what a stack can hold (the allocator passes an uninitialized one), unless
	// the caller set the "no size" value itself.
	rhi::Result SizeQueryOverStaleStack(const rhi::Device* device, const rhi::ResourceDesc* descs, uint32_t count, rhi::ResourceAllocationInfo* out) noexcept {
		for (uint32_t i = 0; out && i < count; ++i) {
			if (out[i].sizeInBytes == (std::numeric_limits<uint64_t>::max)()) continue;
			out[i].offset = 0;
			out[i].alignment = 65536;
			out[i].sizeInBytes = 1ull << 20;
			out[i].systemMemoryTypes = 0;
		}
		++g_sizeQueries;
		g_sizeQueryResult = g_real->getResourceAllocationInfo(device, descs, count, out);
		return g_sizeQueryResult;
	}

	// ---- CPU allocations with guard bytes after each ----
	constexpr size_t kGuardBytes = 128;
	constexpr unsigned char kGuard = 0xA5;
	std::mutex g_guardMutex;
	std::map<void*, size_t> g_guarded;

	void* GuardedAllocate(size_t size, size_t alignment, void*) {
		void* memory = _aligned_malloc(size + kGuardBytes, alignment < 16 ? 16 : alignment);
		if (!memory) return nullptr;
		std::memset(static_cast<unsigned char*>(memory) + size, kGuard, kGuardBytes);
		const std::lock_guard lock(g_guardMutex);
		g_guarded[memory] = size;
		return memory;
	}
	void GuardedFree(void* memory, void*) {
		if (!memory) return;
		{
			const std::lock_guard lock(g_guardMutex);
			g_guarded.erase(memory);
		}
		_aligned_free(memory);
	}
	// Bytes written past the end of a live allocation, over all of them.
	size_t OverwrittenGuardBytes() {
		const std::lock_guard lock(g_guardMutex);
		size_t bytes = 0;
		for (const auto& [memory, size] : g_guarded)
			for (size_t i = 0; i < kGuardBytes; ++i) bytes += static_cast<unsigned char*>(memory)[size + i] != kGuard;
		return bytes;
	}

	struct Setup {
		rhi::DevicePtr device;
		rhi::ma::Allocator* allocator = nullptr;
	};

	// 0 when the device is there.
	int MakeDevice(Setup& setup) {
		rhi::DeviceCreateInfo info{};
		info.backend = rhi::Backend::Vulkan;
		const rhi::Result result = rhi::CreateVulkanDevice(info, setup.device);
		if (rhi::IsOk(result)) return 0;
		std::printf("no Vulkan device (%s), skipped\n", rhi::ResultName(result));
		return kSkip;
	}

	bool MakeAllocator(Setup& setup, const rhi::DeviceVTable* vtable = nullptr, const rhi::ma::AllocationCallbacks* callbacks = nullptr) {
		rhi::ma::AllocatorDesc desc{};
		desc.device = setup.device.Get();
		if (vtable) desc.device.vt = vtable;
		desc.allocationCallbacks = callbacks;
		return rhi::IsOk(rhi::ma::CreateAllocator(&desc, &setup.allocator)) && setup.allocator;
	}

	void StartRecording(Setup& setup) {
		g_real = setup.device.Get().vt;
		g_recording = *g_real;
	}

	rhi::helpers::ResourceDesc BufferDesc(uint64_t bytes, rhi::HeapType heapType) {
		return rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, bytes, heapType, rhi::RF_None, "Regression_rhivk buffer");
	}

	rhi::helpers::ResourceDesc TextureDesc(rhi::Format format, uint32_t width, uint32_t height, rhi::ResourceLayout initial = rhi::ResourceLayout::Undefined) {
		return rhi::helpers::ResourceDesc::Tex2D(rhi::ContentLifetime::Transient, format, rhi::HeapType::DeviceLocal, width, height, 1, 1, 1, initial, nullptr,
			rhi::RF_None, "Regression_rhivk texture");
	}

	// F2: a committed allocation that may alias makes a heap, then a resource placed in it. When the second step fails, the caller must
	// get nothing: a failed call leaves its output empty, as the block path does (BlockVector::CreateResource).
	// The input: a texture whose initial layout d_createPlacedTexture refuses and d_getResourceAllocationInfo does not look at.
	int FailedAliasableCommitted() {
		Setup setup;
		if (const int code = MakeDevice(setup)) return code;
		if (!MakeAllocator(setup)) return Broken("CreateAllocator");
		rhi::ma::AllocationDesc desc{};
		desc.flags = rhi::ma::AllocationFlagCommitted | rhi::ma::AllocationFlagCanAlias;
		rhi::ma::Budget before{}, after{};
		{
			AllocationPtr good;
			const auto texture = TextureDesc(rhi::Format::R8G8B8A8_UNorm, 256, 256);
			if (rhi::Failed(setup.allocator->CreateResource(&desc, &texture, 0, nullptr, good)) || !good) return Broken("a valid texture in a heap of its own");
		}
		setup.allocator->GetBudget(&before, nullptr);
		if (before.stats.allocationCount != 0) return Broken("nothing is left after the valid texture went");
		std::printf("CONTROL ok\n");

		AllocationPtr failed;
		const auto refused = TextureDesc(rhi::Format::R8G8B8A8_UNorm, 256, 256, rhi::ResourceLayout::RenderTarget);
		const rhi::Result result = setup.allocator->CreateResource(&desc, &refused, 0, nullptr, failed);
		if (rhi::IsOk(result)) return Broken("the texture with a RenderTarget initial layout is refused");
		if (failed) {
			setup.allocator->GetBudget(&after, nullptr);
			std::printf("BUG F2: expected an empty AllocationPtr after CreateResource failed (%s), got an allocation of %llu bytes that holds its heap (the "
						"allocator counts %u allocations)\n",
				rhi::ResultName(result), static_cast<unsigned long long>(failed->GetSize()), after.stats.allocationCount);
			// Its destruction would take it out of the list and the budget a second time.
			Leave(kBug);
		}
		setup.allocator->GetBudget(&after, nullptr);
		if (after.stats.allocationCount != 0 || after.stats.blockCount != 0) {
			std::printf("BUG F2: expected 0 allocations and blocks after the failure, got %u and %u\n", after.stats.allocationCount, after.stats.blockCount);
			Leave(kBug);
		}
		setup.allocator->ReleaseThis();
		return kPass;
	}

	// F3: Allocation::SetName. No write may land outside the memory the allocator asked its callbacks for.
	int NameOverrun() {
		Setup setup;
		if (const int code = MakeDevice(setup)) return code;
		rhi::ma::AllocationCallbacks callbacks{};
		callbacks.pAllocate = &GuardedAllocate;
		callbacks.pFree = &GuardedFree;
		if (!MakeAllocator(setup, nullptr, &callbacks)) return Broken("CreateAllocator");
		// The name sits in a larger buffer, so a copy that reads too far still reads this buffer.
		char name[256];
		std::memset(name, 'x', sizeof(name));
		name[40] = 0;

		rhi::ma::PoolDesc poolDesc{};
		poolDesc.blockSize = 1ull << 20;
		rhi::ma::Pool* pool = nullptr;
		if (rhi::Failed(setup.allocator->CreatePool(&poolDesc, &pool)) || !pool) return Broken("CreatePool");
		pool->SetName(name);
		AllocationPtr allocation;
		rhi::ma::AllocationDesc desc{};
		const auto buffer = BufferDesc(65536, rhi::HeapType::DeviceLocal);
		if (rhi::Failed(setup.allocator->CreateResource(&desc, &buffer, 0, nullptr, allocation)) || !allocation) return Broken("a buffer");
		if (OverwrittenGuardBytes() != 0) return Broken("Pool::SetName and a buffer leave the guard bytes alone");
		std::printf("CONTROL ok\n");

		allocation->SetName(name);
		if (const size_t bytes = OverwrittenGuardBytes()) {
			std::printf("BUG F3: expected 0 bytes written past the name's memory, got %zu (name of 41 bytes with its terminator)\n", bytes);
			Leave(kBug);
		}
		allocation.Reset();
		pool->ReleaseThis();
		setup.allocator->ReleaseThis();
		return kPass;
	}

	LONG CALLBACK OnException(EXCEPTION_POINTERS* info) {
		if (info->ExceptionRecord->ExceptionCode != EXCEPTION_INT_DIVIDE_BY_ZERO) return EXCEPTION_CONTINUE_SEARCH;
		std::printf("BUG F4: expected BeginPass to return Ok with no moves, got an integer division by zero\n");
		Leave(kBug);
	}

	// F4: a defragmentation pass over a pool with two blocks and no allocation has nothing to move: BeginPass returns Ok.
	int DefragmentEmptyPool() {
		Setup setup;
		if (const int code = MakeDevice(setup)) return code;
		if (!MakeAllocator(setup)) return Broken("CreateAllocator");
		rhi::ma::PoolDesc poolDesc{};
		poolDesc.blockSize = 1ull << 20;
		poolDesc.minBlockCount = 2;
		poolDesc.heapFlags = rhi::HeapFlags::DenyRtDsTextures | rhi::HeapFlags::DenyNonRtDsTextures;
		rhi::ma::Pool* pool = nullptr;
		if (rhi::Failed(setup.allocator->CreatePool(&poolDesc, &pool)) || !pool) return Broken("CreatePool");
		rhi::ma::Statistics stats{};
		pool->GetStatistics(&stats);
		if (stats.blockCount != 2 || stats.allocationCount != 0) return Broken("the pool has two empty blocks");

		const auto pass = [&](rhi::ma::DefragmentationFlags algorithm, rhi::Result& result, uint32_t& moves) {
			rhi::ma::DefragmentationDesc desc{};
			desc.flags = algorithm;
			rhi::ma::DefragmentationContext* context = nullptr;
			if (rhi::Failed(pool->BeginDefragmentation(&desc, &context)) || !context) return false;
			rhi::ma::DefragmentationPassMoveInfo info{};
			result = context->BeginPass(&info);
			moves = info.moveCount;
			context->ReleaseThis();
			return true;
		};
		rhi::Result result = rhi::Result::Failed;
		uint32_t moves = 0;
		if (!pass(rhi::ma::DefragmentationFlagsAlgorithmFast, result, moves) || result != rhi::Result::Ok || moves != 0)
			return Broken("the Fast algorithm finds nothing to move in the empty pool");
		std::printf("CONTROL ok\n");

		AddVectoredExceptionHandler(1, &OnException);
		// Balanced, which is also what a DefragmentationDesc without flags gets.
		if (!pass(rhi::ma::DefragmentationFlagsAlgorithmBalanced, result, moves)) return Broken("BeginDefragmentation");
		if (result != rhi::Result::Ok || moves != 0) {
			std::printf("BUG F4: expected Ok and 0 moves, got %s and %u\n", rhi::ResultName(result), moves);
			Leave(kBug);
		}
		pool->ReleaseThis();
		setup.allocator->ReleaseThis();
		return kPass;
	}

	// F11: CreateVirtualBlock as the header declares it. The bug was a definition with another signature, so that this did not link.
	int VirtualBlockLinks() {
		rhi::ma::VirtualBlockDesc desc{};
		desc.size = 1024;
		rhi::ma::VirtualBlock* block = nullptr;
		if (rhi::ma::CreateVirtualBlock(&desc, &block) != rhi::Result::Ok || !block) return kBug;
		rhi::ma::VirtualAllocationDesc wanted{};
		wanted.size = 256;
		rhi::ma::VirtualAllocation allocation{};
		uint64_t offset = 1;
		const bool made = block->Allocate(&wanted, &allocation, &offset) == rhi::Result::Ok;
		if (made) block->FreeAllocation(allocation);
		const bool empty = block->IsEmpty() != 0;
		block->ReleaseThis();
		std::printf("CONTROL ok\n");
		if (!made || offset % 4 != 0 || !empty) {
			std::printf("BUG F11: expected an allocation of 256 bytes and an empty block after it\n");
			return kBug;
		}
		return kPass;
	}

	// F12: a pass skips up to 15 allocations too large for its byte limit before it gives up. The count belongs to the pass: here every
	// pass skips the same 6 and then has one to move, four times.
	int IgnoredAllocationsPerPass() {
		constexpr uint64_t kSmall = 65536;
		constexpr uint32_t kSmallPerBlock = 32, kHoles = 4, kLarge = 6;
		Setup setup;
		if (const int code = MakeDevice(setup)) return code;
		if (!MakeAllocator(setup)) return Broken("CreateAllocator");
		rhi::ma::PoolDesc poolDesc{};
		poolDesc.blockSize = kSmall * kSmallPerBlock;
		poolDesc.heapFlags = rhi::HeapFlags::DenyRtDsTextures | rhi::HeapFlags::DenyNonRtDsTextures;
		rhi::ma::Pool* pool = nullptr;
		if (rhi::Failed(setup.allocator->CreatePool(&poolDesc, &pool)) || !pool) return Broken("CreatePool");
		int code = kPass;
		{
			const auto allocate = [&](uint64_t size, AllocationPtr& out) {
				rhi::ma::AllocationDesc desc{};
				desc.customPool = pool;
				rhi::ResourceAllocationInfo info{};
				info.alignment = kSmall;
				info.sizeInBytes = size;
				return rhi::IsOk(setup.allocator->AllocateMemory(desc, info, out));
			};
			// The first block is full of small ones; the second starts with four small ones, then holds the large ones, which a pass
			// meets first (it goes from the last offset down).
			AllocationPtr first[kSmallPerBlock], smallOnes[kHoles], large[kLarge];
			for (auto& allocation : first) if (!allocate(kSmall, allocation)) return Broken("the first block's allocations");
			for (auto& allocation : smallOnes) if (!allocate(kSmall, allocation)) return Broken("the second block's small allocations");
			for (auto& allocation : large) if (!allocate(2 * kSmall, allocation)) return Broken("the second block's large allocations");
			rhi::ma::Statistics stats{};
			pool->GetStatistics(&stats);
			if (stats.blockCount != 2) return Broken("the pool has two blocks");
			for (uint32_t i = 0; i < kHoles; ++i) first[i].Reset();

			rhi::ma::DefragmentationDesc desc{};
			desc.flags = rhi::ma::DefragmentationFlagsAlgorithmFast;
			desc.maxBytesPerPass = kSmall;
			rhi::ma::DefragmentationContext* context = nullptr;
			if (rhi::Failed(pool->BeginDefragmentation(&desc, &context)) || !context) return Broken("BeginDefragmentation");
			uint32_t moved = 0;
			for (uint32_t pass = 0; pass < kHoles; ++pass) {
				rhi::ma::DefragmentationPassMoveInfo info{};
				(void)context->BeginPass(&info);
				if (pass == 0 && info.moveCount != 1) return Broken("the first pass skips the large allocations and moves a small one");
				moved += info.moveCount;
				(void)context->EndPass(&info);
			}
			context->ReleaseThis();
			std::printf("CONTROL ok\n");
			if (moved != kHoles) {
				std::printf("BUG F12: expected %u passes to move %u allocations, got %u\n", kHoles, kHoles, moved);
				code = kBug;
			}
		}
		pool->ReleaseThis();
		setup.allocator->ReleaseThis();
		return code;
	}

	// F5: a resource made in a pool lives in the pool's heap type: AllocationDesc::customPool wins, and GetPlacement reports the pool's.
	int PoolHeapTypeCommitted() {
		Setup setup;
		if (const int code = MakeDevice(setup)) return code;
		StartRecording(setup);
		g_recording.createCommittedResource = &RecordCommitted;
		if (!MakeAllocator(setup, &g_recording)) return Broken("CreateAllocator");
		rhi::ma::PoolDesc poolDesc{};
		poolDesc.heapType = rhi::HeapType::Upload;
		poolDesc.flags = rhi::ma::PoolFlagsAlwaysCommitted;
		rhi::ma::Pool* pool = nullptr;
		if (rhi::Failed(setup.allocator->CreatePool(&poolDesc, &pool)) || !pool) return Broken("CreatePool");
		rhi::ma::AllocationDesc desc{};
		desc.customPool = pool;
		{
			AllocationPtr matching;
			const auto buffer = BufferDesc(65536, rhi::HeapType::Upload);
			g_creations = 0;
			if (rhi::Failed(setup.allocator->CreateResource(&desc, &buffer, 0, nullptr, matching)) || g_creations != 1 ||
				g_committedHeapType != rhi::HeapType::Upload || matching->GetPlacement().heapType != rhi::HeapType::Upload)
				return Broken("a buffer that names the pool's heap type is made in it");
		}
		std::printf("CONTROL ok\n");

		int code = kPass;
		{
			AllocationPtr plain;
			const auto buffer = BufferDesc(65536, rhi::HeapType::DeviceLocal);  // ResourceDesc's default heap type
			g_creations = 0;
			const rhi::Result result = setup.allocator->CreateResource(&desc, &buffer, 0, nullptr, plain);
			// Refusing the mismatch would be a fix too.
			if (rhi::IsOk(result) && g_committedHeapType != rhi::HeapType::Upload) {
				std::printf("BUG F5: expected the pool's heap type %u (Upload), got a resource made in heap type %u, reported as %u by GetPlacement\n",
					static_cast<unsigned>(rhi::HeapType::Upload), static_cast<unsigned>(g_committedHeapType), static_cast<unsigned>(plain->GetPlacement().heapType));
				code = kBug;
			}
		}
		pool->ReleaseThis();
		setup.allocator->ReleaseThis();
		return code;
	}

	// F6: a resource whose size query fails has no size, so the allocator must not go on to make memory for it. D3D12's query gives
	// UINT64_MAX then, which GetResourceAllocationInfoMiddle checks; Vulkan's leaves the struct alone and returns an error nobody reads.
	int FailedSizeQuery() {
		Setup setup;
		if (const int code = MakeDevice(setup)) return code;
		StartRecording(setup);
		g_recording.getResourceAllocationInfo = &SizeQueryOverStaleStack;
		if (!MakeAllocator(setup, &g_recording)) return Broken("CreateAllocator");
		rhi::ma::AllocationDesc desc{};
		{
			AllocationPtr good;
			const auto texture = TextureDesc(rhi::Format::R8G8B8A8_UNorm, 64, 64);
			if (rhi::Failed(setup.allocator->CreateResource(&desc, &texture, 0, nullptr, good)) || !good || g_sizeQueries == 0 ||
				rhi::Failed(g_sizeQueryResult))
				return Broken("a valid texture");
		}
		// From here every creation is counted and refused, so no invalid request reaches the driver.
		g_recording.createCommittedResource = &RefuseCommitted;
		g_recording.createPlacedResource = &RefusePlaced;
		g_recording.createHeap = &RefuseHeap;
		AllocationPtr bad;
		const auto texture = TextureDesc(rhi::Format::Unknown, 64, 64);
		g_creations = 0;
		const rhi::Result result = setup.allocator->CreateResource(&desc, &texture, 0, nullptr, bad);
		if (rhi::IsOk(g_sizeQueryResult) || rhi::IsOk(result)) return Broken("the size query of a texture without a format fails, and so does its creation");
		std::printf("CONTROL ok\n");
		if (g_creations != 0) {
			std::printf("BUG F6: expected no heap or resource creation after the size query failed (%s), got %u\n", rhi::ResultName(g_sizeQueryResult), g_creations);
			Leave(kBug);
		}
		setup.allocator->ReleaseThis();
		return kPass;
	}

	// F7: a footprint's row pitch is a whole number of texels: VkBufferImageCopy::bufferRowLength is in texels, so a copy cannot step
	// any other pitch. d_getCopyableFootprints means to give that (it aligns the pitch to the texel size after 256).
	int FootprintPitch() {
		Setup setup;
		if (const int code = MakeDevice(setup)) return code;
		rhi::Device& device = setup.device.Get();
		const auto pitch = [&](rhi::Format format, uint32_t& out) {
			rhi::ResourcePtr texture;
			const auto desc = TextureDesc(format, 100, 4);
			if (rhi::Failed(device.CreateCommittedResource(desc, texture))) return false;
			rhi::FootprintRangeDesc range{};
			range.texture = texture->GetHandle();
			rhi::CopyableFootprint footprint{};
			if (device.GetCopyableFootprints(range, &footprint, 1).count != 1) return false;
			out = footprint.rowPitch;
			return true;
		};
		uint32_t rowPitch = 0;
		// 100 texels of 16 bytes: 1600, up to a multiple of 256.
		if (!pitch(rhi::Format::R32G32B32A32_Float, rowPitch) || rowPitch != 1792) return Broken("the row pitch of 100 RGBA32F texels is 1792");
		std::printf("CONTROL ok\n");
		if (!pitch(rhi::Format::R32G32B32_Float, rowPitch)) {
			std::printf("no RGB32F textures on this device, skipped\n");
			return kSkip;
		}
		// 100 texels of 12 bytes: 1200, up to a multiple of 256 and of 12 (768): 1536.
		if (rowPitch % 12 != 0 || rowPitch % 256 != 0 || rowPitch < 1200) {
			std::printf("BUG F7: expected a row pitch that is a multiple of 12 and 256 (1536), got %u, which a copy steps as %u bytes\n", rowPitch,
				rowPitch / 12 * 12);
			return kBug;
		}
		return kPass;
	}
}

int main(int argc, char** argv) {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	const std::string finding = argc > 1 ? argv[1] : "";
	if (finding == "F2") return FailedAliasableCommitted();
	if (finding == "F3") return NameOverrun();
	if (finding == "F4") return DefragmentEmptyPool();
	if (finding == "F5") return PoolHeapTypeCommitted();
	if (finding == "F6") return FailedSizeQuery();
	if (finding == "F7") return FootprintPitch();
	if (finding == "F11") return VirtualBlockLinks();
	if (finding == "F12") return IgnoredAllocationsPerPass();
	std::fprintf(stderr, "usage: rhivk_Allocator F2|F3|F4|F5|F6|F7|F11|F12\n");
	return kBroken;
}
