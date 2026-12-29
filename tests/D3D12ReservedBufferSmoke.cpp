// Reserved buffers on D3D12 (Device::CreateReservedBuffer, Queue::UpdateBufferTiles).
//   BasicRHID3D12ReservedBufferSmoke [tiles] [read] [dstorage] [clusters]   the checks, with the debug layer; all of them without arguments
//   BasicRHID3D12ReservedBufferSmoke timing                                 what mapping, reading, tracing and freeing cost, without it
//   BasicRHID3D12ReservedBufferSmoke readtiming                             the reading alone
// Every access stays inside the test's own buffers, and tiles lose their memory only after WaitIdle or a fence of each queue
// that used them. Exit codes: 0 pass, 1 fail, 77 skip (no reserved buffers).
#include "rhi.h"
#include "rhi_helpers.h"
#include "rhi_interop_dx12.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "D3D12ReservedBufferSmoke_CSFill.h"
#include "D3D12ReservedBufferSmoke_CSReadBlocks.h"
#include "D3D12ReservedBufferSmoke_CSReadLinear.h"
#include "D3D12ReservedBufferSmoke_CSReadRandom.h"
#include "D3D12ReservedBufferSmoke_CSTrace.h"
#ifdef BASICRHI_TEST_DIRECTSTORAGE
#include <dstorage.h>
#endif

extern "C" {
	__declspec(dllexport) extern const UINT D3D12SDKVersion = 722;
	__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D\\";
}

namespace {
	constexpr int kSkip = 77;
	constexpr uint64_t kMiB = 1ull << 20;
	const auto kAsFlags = static_cast<rhi::ResourceFlags>(rhi::RF_AllowUnorderedAccess | rhi::RF_RaytracingAccelerationStructure);

	int g_failures = 0;
	bool Expect(bool ok, const char* what) {
		if (!ok) {
			std::fprintf(stderr, "FAILED: %s\n", what);
			++g_failures;
		}
		return ok;
	}
	bool Check(rhi::Result result, const char* what) {
		if (rhi::IsOk(result)) return true;
		std::fprintf(stderr, "FAILED: %s: %s\n", what, rhi::ResultName(result));
		++g_failures;
		return false;
	}

	using Clock = std::chrono::steady_clock;
	double Ms(Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); }
	double Percentile(std::vector<double> v, double p) {
		if (v.empty()) return 0.0;
		std::sort(v.begin(), v.end());
		return v[std::min(v.size() - 1, static_cast<size_t>(p * static_cast<double>(v.size() - 1) + 0.5))];
	}

	struct Context {
		rhi::DevicePtr device;
		rhi::Queue queue;
		rhi::CommandAllocatorPtr allocator;
		rhi::CommandListPtr list;
		rhi::DescriptorHeapPtr heap, samplers;
		rhi::PipelineLayoutPtr layout;
		rhi::PipelinePtr fill, readRandom, readBlocks, readLinear, trace;
		std::vector<rhi::ResourcePtr> keep;
		uint32_t nextSlot = 0;
		RayTracingFeatureInfo rt{};
	};

	rhi::Resource MakeBuffer(Context& c, uint64_t bytes, rhi::HeapType heap, rhi::ResourceFlags flags, const char* name) {
		rhi::ResourcePtr buffer;
		if (!Check(c.device->CreateCommittedResource(rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, bytes, heap, flags, name), buffer), name)) return {};
		c.keep.push_back(std::move(buffer));
		return c.keep.back().Get();
	}
	rhi::Resource MakeUav(Context& c, uint64_t bytes, const char* name) { return MakeBuffer(c, bytes, rhi::HeapType::DeviceLocal, rhi::RF_AllowUnorderedAccess, name); }
	template <class T>
	rhi::Resource MakeUpload(Context& c, const std::vector<T>& data, const char* name) {
		const uint64_t bytes = data.size() * sizeof(T);
		rhi::Resource buffer = MakeBuffer(c, bytes, rhi::HeapType::Upload, {}, name);
		void* mapped = nullptr;
		buffer.Map(&mapped, 0, bytes);
		if (!mapped) return {};
		std::memcpy(mapped, data.data(), bytes);
		buffer.Unmap(0, bytes);
		return buffer;
	}
	uint64_t Va(Context& c, rhi::Resource buffer, uint64_t offset = 0) { return c.device->GetBufferDeviceAddress({ buffer.GetHandle(), offset }); }

	bool Submit(Context& c, const std::function<void(rhi::CommandList&)>& record) {
		rhi::CommandList list = c.list.Get();
		list.SetDescriptorHeaps(c.heap->GetHandle(), c.samplers->GetHandle());
		list.BindLayout(c.layout->GetHandle());
		record(list);
		list.End();
		const rhi::CommandList lists[] = { list };
		const bool ok = Check(c.queue.Submit(lists, {}), "Submit") && Check(c.device->WaitIdle(), "WaitIdle");
		list.Recycle(c.allocator.Get());
		return ok;
	}
	template <class T>
	std::vector<T> Readback(Context& c, rhi::Resource source, uint64_t offset, uint64_t count) {
		const uint64_t bytes = count * sizeof(T);
		rhi::ResourcePtr readback;
		std::vector<T> out(count);
		if (!Check(c.device->CreateCommittedResource(rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, bytes, rhi::HeapType::Readback, {}, "readback"), readback), "readback") ||
			!Submit(c, [&](rhi::CommandList& list) { list.CopyBufferRegion(readback->GetHandle(), 0, source.GetHandle(), offset, bytes); }))
			return {};
		void* mapped = nullptr;
		readback->Map(&mapped, 0, bytes);
		std::memcpy(out.data(), mapped, bytes);
		readback->Unmap(0, 0);
		return out;
	}

	uint32_t RawUav(Context& c, rhi::Resource buffer, uint64_t bytes) {
		rhi::UavDesc uav{};
		uav.dimension = rhi::UavDim::Buffer;
		uav.buffer.kind = rhi::BufferViewKind::Raw;
		uav.buffer.firstElement = 0;
		uav.buffer.numElements = static_cast<uint32_t>(bytes / 4);
		uav.buffer.structureByteStride = 0;
		uav.buffer.counterOffsetInBytes = 0;
		Check(c.device->CreateUnorderedAccessView({ c.heap->GetHandle(), c.nextSlot }, buffer.GetHandle(), uav), "raw UAV");
		return c.nextSlot++;
	}
	uint32_t RawSrv(Context& c, rhi::Resource buffer, uint64_t bytes) {
		rhi::SrvDesc srv{};
		srv.dimension = rhi::SrvDim::Buffer;
		srv.formatOverride = rhi::Format::Unknown;
		srv.buffer.kind = rhi::BufferViewKind::Raw;
		srv.buffer.firstElement = 0;
		srv.buffer.numElements = static_cast<uint32_t>(bytes / 4);
		srv.buffer.structureByteStride = 0;
		Check(c.device->CreateShaderResourceView({ c.heap->GetHandle(), c.nextSlot }, buffer.GetHandle(), srv), "raw SRV");
		return c.nextSlot++;
	}
	void GlobalBarrier(rhi::CommandList& list, rhi::Resource buffer) {
		rhi::BufferBarrier barrier{};
		barrier.buffer = buffer.GetHandle();
		barrier.beforeSync = barrier.afterSync = rhi::ResourceSyncState::All;
		barrier.beforeAccess = barrier.afterAccess = rhi::ResourceAccessType::UnorderedAccess;
		list.Barriers(rhi::BarrierBatch{ .buffers = { &barrier, 1 } });
	}
	void Dispatch(rhi::CommandList& list, const rhi::PipelinePtr& pipeline, const uint32_t (&constants)[5], uint32_t x, uint32_t y) {
		list.BindPipeline(pipeline->GetHandle());
		list.PushConstants(rhi::ShaderStage::Compute, 0, 0, 0, 5, constants);
		list.Dispatch(x, y, 1);
	}
	bool Fill(Context& c, rhi::Resource buffer, uint64_t bytes, uint32_t seed, bool noise = false) {
		const uint32_t constants[5] = { RawUav(c, buffer, bytes), 0, static_cast<uint32_t>(bytes), noise, seed };
		const uint32_t groups = static_cast<uint32_t>((bytes + 64 * 4096 - 1) / (64 * 4096));
		return Submit(c, [&](rhi::CommandList& list) { Dispatch(list, c.fill, constants, std::min(groups, 1024u), (groups + 1023) / 1024); });
	}
	uint32_t FillValue(uint64_t offset, uint32_t seed) { return static_cast<uint32_t>(offset) * 2654435761u + seed; }

	// A reserved buffer and one heap per slab.
	struct SlabPool {
		rhi::ResourcePtr buffer;
		std::vector<rhi::HeapPtr> heaps;  // empty: the slab has no memory
		uint64_t slabBytes = 0;
	};
	rhi::HeapPtr MakeHeap(Context& c, uint64_t bytes, bool zeroed = true) {
		rhi::HeapPtr heap;
		rhi::HeapDesc desc{ .sizeBytes = bytes, .memory = rhi::HeapType::DeviceLocal, .flags = rhi::HeapFlags::AllowOnlyBuffers, .debugName = "slab" };
		if (!zeroed) desc.flags = static_cast<rhi::HeapFlags>(static_cast<uint32_t>(desc.flags) | static_cast<uint32_t>(rhi::HeapFlags::CreateNotZeroed));
		Check(c.device->CreateHeap(desc, heap), "CreateHeap");
		return heap;
	}
	SlabPool MakePool(Context& c, uint64_t slabBytes, uint32_t slabs, rhi::ResourceFlags flags, const char* name) {
		SlabPool pool;
		pool.slabBytes = slabBytes;
		pool.heaps.resize(slabs);
		Check(c.device->CreateReservedBuffer(rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, slabBytes * slabs, rhi::HeapType::DeviceLocal, flags, name), pool.buffer), name);
		return pool;
	}
	rhi::Result Tiles(rhi::Queue& queue, const SlabPool& pool, uint32_t slab, rhi::HeapHandle heap) {
		return queue.UpdateBufferTiles({ pool.buffer->GetHandle(), slab * pool.slabBytes, pool.slabBytes, heap, 0 });
	}
	bool MapSlab(Context& c, SlabPool& pool, uint32_t slab, rhi::HeapPtr heap) {
		if (!heap) return false;
		pool.heaps[slab] = std::move(heap);
		return Check(Tiles(c.queue, pool, slab, pool.heaps[slab]->GetHandle()), "map slab");
	}
	// The caller has waited for the device. Returns the heap once the queue has passed the unmap.
	rhi::HeapPtr UnmapSlab(Context& c, SlabPool& pool, uint32_t slab) {
		Check(Tiles(c.queue, pool, slab, {}), "unmap slab");
		Check(c.device->WaitIdle(), "WaitIdle");
		return std::move(pool.heaps[slab]);
	}

	// ---------------------------------------------------------------------------------------------------------------
	void RunTiles(Context& c) {
		constexpr uint64_t kSlab = 4 * kMiB;
		SlabPool pool = MakePool(c, kSlab, 4, rhi::RF_AllowUnorderedAccess, "tiles pool");
		if (!pool.buffer) return;
		// Runs outside the buffer or the heap, or not on tile borders, are refused before the driver sees them.
		{
			rhi::HeapPtr heap = MakeHeap(c, kSlab);
			const auto refused = [&](uint64_t offset, uint64_t bytes, uint64_t heapOffset) {
				return c.queue.UpdateBufferTiles({ pool.buffer->GetHandle(), offset, bytes, heap->GetHandle(), heapOffset }) == rhi::Result::InvalidArgument;
			};
			Expect(refused(kSlab * 4, rhi::kBufferTileBytes, 0) && refused(0, kSlab, rhi::kBufferTileBytes) && refused(4096, rhi::kBufferTileBytes, 0) && refused(0, 4096, 0), "bad runs are refused");
		}
		// Slabs 0 and 2 get memory, 1 and 3 have none. Shader and copy see the values, or zero.
		if (!MapSlab(c, pool, 0, MakeHeap(c, kSlab)) || !MapSlab(c, pool, 2, MakeHeap(c, kSlab))) return;
		if (!Fill(c, pool.buffer.Get(), kSlab * 4, 7)) return;
		const auto verify = [&](uint32_t mappedMask, uint32_t seed, const char* what) {
			const auto data = Readback<uint32_t>(c, pool.buffer.Get(), 0, kSlab * 4 / 4);
			bool ok = data.size() == kSlab;
			for (uint64_t i = 0; ok && i < data.size(); ++i)
				ok = data[i] == ((mappedMask >> (i * 4 / kSlab) & 1u) ? FillValue(i * 4, seed) : 0u);
			Expect(ok, what);
		};
		verify(0b0101, 7, "slabs without memory read zero, the others what was written");
		// The same through a shader: the sum over all of the buffer equals the sum of the mapped slabs.
		{
			rhi::Resource sums = MakeUav(c, 4096, "sums");
			const uint32_t constants[5] = { RawSrv(c, pool.buffer.Get(), kSlab * 4), RawUav(c, sums, 4096), static_cast<uint32_t>(kSlab * 4), 16, 0 };
			Submit(c, [&](rhi::CommandList& list) { Dispatch(list, c.readLinear, constants, 1024, 1); });
			const auto got = Readback<uint32_t>(c, sums, 0, 1024);
			bool ok = got.size() == 1024;
			for (uint32_t group = 0; ok && group < 1024; ++group) {
				uint32_t sum = 0;
				for (uint64_t load = 0; load < 64 * 16; ++load) {
					const uint64_t at = (group * 64ull * 16 + load) * 16;
					if (at / kSlab % 2 == 0) sum += FillValue(at, 7) ^ FillValue(at + 4, 7) ^ FillValue(at + 8, 7) ^ FillValue(at + 12, 7);
				}
				ok = got[group] == sum;
			}
			Expect(ok, "a shader reads zero from tiles without memory");
		}
		// The memory of slab 0 moves to slab 3 with its contents, and slab 0 gets none.
		rhi::HeapPtr moved = UnmapSlab(c, pool, 0);
		if (!MapSlab(c, pool, 3, std::move(moved))) return;
		const auto data = Readback<uint32_t>(c, pool.buffer.Get(), 0, kSlab);
		bool ok = data.size() == kSlab;
		for (uint64_t i = 0; ok && i < data.size(); ++i) {
			const uint64_t slab = i * 4 / kSlab, at = i * 4 % kSlab;
			ok = data[i] == (slab == 2 ? FillValue(i * 4, 7) : slab == 3 ? FillValue(at, 7) : 0u);
		}
		Expect(ok, "a heap mapped elsewhere brings its contents");
		// Every queue may map.
		for (const auto kind : { rhi::QueueKind::Graphics, rhi::QueueKind::Compute, rhi::QueueKind::Copy }) {
			rhi::Queue queue = c.device->GetQueue(kind);
			rhi::HeapPtr heap = MakeHeap(c, kSlab);
			Check(Tiles(queue, pool, 1, heap->GetHandle()), "map on a queue");
			Check(c.device->WaitIdle(), "WaitIdle");
			Fill(c, pool.buffer.Get(), kSlab * 4, 11 + static_cast<uint32_t>(kind));
			verify(0b1110, 11 + static_cast<uint32_t>(kind), "a slab mapped on another queue is written and read");
			Check(Tiles(queue, pool, 1, {}), "unmap on a queue");
			Check(c.device->WaitIdle(), "WaitIdle");
			verify(0b1100, 11 + static_cast<uint32_t>(kind), "a slab unmapped on another queue reads zero");
			std::printf("tiles: queue kind %u maps and unmaps\n", static_cast<uint32_t>(kind));
		}
		for (uint32_t slab : { 2u, 3u }) (void)UnmapSlab(c, pool, slab);
	}

	// ---------------------------------------------------------------------------------------------------------------
	double TicksToMs(Context& c, uint64_t ticks) {
		static const double perMs = static_cast<double>(c.device->GetTimestampCalibration(rhi::QueueKind::Graphics).ticksPerSecond) / 1000.0;
		return static_cast<double>(ticks) / perMs;
	}

	// How a reserved buffer gets its memory in RunRead.
	struct Backing {
		const char* name;
		uint64_t heapBytes, runBytes;  // each heap is mapped in runs of runBytes; 0: a placed buffer, for the noise of the measurement
		bool shuffled;                 // runs in an order that is not the address order, as slabs are after a while
	};
	// The same bytes in a placed buffer and in a reserved one.
	void RunRead(Context& c, uint64_t bytes, std::initializer_list<Backing> backings, uint32_t loads, uint32_t rounds, bool timing, bool noise = false) {
		rhi::HeapPtr placedHeap = MakeHeap(c, bytes);
		rhi::ResourcePtr placed;
		if (!Check(c.device->CreatePlacedResource(placedHeap->GetHandle(), 0, rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, bytes, rhi::HeapType::DeviceLocal, rhi::RF_AllowUnorderedAccess, "placed"), placed), "placed")) return;
		if (!Fill(c, placed.Get(), bytes, 3, noise)) return;
		rhi::Resource sums = MakeUav(c, 4096, "sums"), ticks = MakeBuffer(c, 4 * 8, rhi::HeapType::Readback, {}, "ticks");
		const uint32_t output = RawUav(c, sums, 4096), placedSrv = RawSrv(c, placed.Get(), bytes);
		rhi::QueryPoolPtr queries;
		if (!Check(c.device->CreateQueryPool({ .type = rhi::QueryType::Timestamp, .count = 4 }, queries), "query pool")) return;
		const std::pair<const char*, const rhi::PipelinePtr*> patterns[] = { { "random", &c.readRandom }, { "blocks", &c.readBlocks }, { "linear", &c.readLinear } };
		for (const Backing& backing : backings) {
			std::vector<rhi::HeapPtr> heaps;
			rhi::ResourcePtr reserved;
			const auto desc = rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, bytes, rhi::HeapType::DeviceLocal, rhi::RF_AllowUnorderedAccess, backing.name);
			if (backing.runBytes == 0) heaps.push_back(MakeHeap(c, bytes));
			if (!Check(backing.runBytes ? c.device->CreateReservedBuffer(desc, reserved) : c.device->CreatePlacedResource(heaps[0]->GetHandle(), 0, desc, reserved), backing.name)) return;
			const uint64_t runs = backing.runBytes ? bytes / backing.runBytes : 0;
			for (uint64_t run = 0; run < runs; ++run) {
				if (run * backing.runBytes % backing.heapBytes == 0) heaps.push_back(MakeHeap(c, backing.heapBytes));
				const uint64_t to = backing.shuffled ? (run * 5 + 3) % runs : run;
				if (!Check(c.queue.UpdateBufferTiles({ reserved->GetHandle(), to * backing.runBytes, backing.runBytes, heaps.back()->GetHandle(), run * backing.runBytes % backing.heapBytes }), "map")) return;
			}
			if (!Fill(c, reserved.Get(), bytes, 3, noise)) return;
			const uint32_t srvs[2] = { placedSrv, RawSrv(c, reserved.Get(), bytes) };
			for (const auto& [patternName, pipeline] : patterns) {
				std::vector<double> times[2];
				std::vector<uint32_t> first;
				for (uint32_t round = 0; round < rounds; ++round) {
					Submit(c, [&](rhi::CommandList& list) {
						for (uint32_t k = 0; k < 2; ++k) {
							const uint32_t which = (k + round) % 2;
							const uint32_t constants[5] = { srvs[which], output, static_cast<uint32_t>(bytes), loads, timing ? round * 977u : 0u };
							GlobalBarrier(list, sums);
							list.WriteTimestamp(queries->GetHandle(), which * 2, rhi::Stage::Bottom);
							Dispatch(list, *pipeline, constants, 1024, 1);
							GlobalBarrier(list, sums);
							list.WriteTimestamp(queries->GetHandle(), which * 2 + 1, rhi::Stage::Bottom);
						}
						list.ResolveQueryData(queries->GetHandle(), 0, 4, ticks.GetHandle(), 0);
					});
					uint64_t* mapped = nullptr;
					ticks.Map(reinterpret_cast<void**>(&mapped), 0, 32);
					for (int i = 0; i < 2 && mapped; ++i) times[i].push_back(TicksToMs(c, mapped[i * 2 + 1] - mapped[i * 2]));
					ticks.Unmap(0, 0);
					// Which buffer was read last changes with the round, its sums do not.
					if (!timing) {
						const auto got = Readback<uint32_t>(c, sums, 0, 1024);
						if (first.empty()) first = got;
						Expect(got == first, "placed and reserved buffers read the same");
					}
				}
				if (timing)
					std::printf("read %s %s, %-34s %.3f ms (10-90 %% %.3f to %.3f), placed %.3f (%.3f to %.3f): %+.2f %%\n", noise ? "noise" : "steps", patternName, backing.name, Percentile(times[1], 0.5), Percentile(times[1], 0.1), Percentile(times[1], 0.9),
						Percentile(times[0], 0.5), Percentile(times[0], 0.1), Percentile(times[0], 0.9), (Percentile(times[1], 0.5) / Percentile(times[0], 0.5) - 1.0) * 100.0);
			}
			Check(c.device->WaitIdle(), "WaitIdle");
			reserved.Reset();
		}
	}

	void RunReadTiming(Context& c) {
		for (const bool noise : { true, false })
			RunRead(c, 512 * kMiB,
				{ { "placed again", 0, 0, false }, { "one heap", 512 * kMiB, 512 * kMiB, false }, { "16 MiB heaps in order", 16 * kMiB, 16 * kMiB, false }, { "16 MiB heaps shuffled", 16 * kMiB, 16 * kMiB, true },
					{ "4 MiB heaps shuffled", 4 * kMiB, 4 * kMiB, true } },
				512, 24, true, noise);
	}

	// ---------------------------------------------------------------------------------------------------------------
	void RunDirectStorage([[maybe_unused]] Context& c) {
#ifdef BASICRHI_TEST_DIRECTSTORAGE
		(void)LoadLibraryW(std::filesystem::path(BASICRHI_TEST_DIRECTSTORAGE "/dstoragecore.dll").wstring().c_str());
		const HMODULE library = LoadLibraryW(std::filesystem::path(BASICRHI_TEST_DIRECTSTORAGE "/dstorage.dll").make_preferred().wstring().c_str());
		using GetFactory = HRESULT(WINAPI*)(REFIID, void**);
		const auto getFactory = library ? reinterpret_cast<GetFactory>(reinterpret_cast<void*>(GetProcAddress(library, "DStorageGetFactory"))) : nullptr;
		if (!getFactory) {
			std::puts("dstorage: skipped, its library does not load");
			return;
		}
		// 64 pages of 96 KiB: no divisor of the 4 MiB slab, so one page lies across a slab border.
		constexpr uint64_t kSlab = 4 * kMiB, kPage = 96 * 1024;
		constexpr uint32_t kPages = 64;
		std::vector<uint32_t> contents(kPages * kPage / 4);
		for (size_t i = 0; i < contents.size(); ++i) contents[i] = static_cast<uint32_t>(i) * 2246822519u + 5u;
		const auto path = std::filesystem::temp_directory_path() / ("basicrhi_reserved_" + std::to_string(GetCurrentProcessId()) + ".bin");
		std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(contents.data()), static_cast<std::streamsize>(contents.size() * 4));
		{
			SlabPool pool = MakePool(c, kSlab, 3, rhi::RF_AllowUnorderedAccess, "dstorage pool");
			if (!MapSlab(c, pool, 1, MakeHeap(c, kSlab)) || !MapSlab(c, pool, 0, MakeHeap(c, kSlab)) || !Check(c.device->WaitIdle(), "WaitIdle")) return;
			Microsoft::WRL::ComPtr<IDStorageFactory> factory;
			Microsoft::WRL::ComPtr<IDStorageQueue> queue;
			Microsoft::WRL::ComPtr<IDStorageFile> file;
			Microsoft::WRL::ComPtr<IDStorageStatusArray> status;
			DSTORAGE_QUEUE_DESC desc{};
			desc.Capacity = DSTORAGE_MIN_QUEUE_CAPACITY;
			desc.Priority = DSTORAGE_PRIORITY_NORMAL;
			desc.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
			desc.Device = rhi::dx12::get_device(c.device.Get());
			if (!Expect(SUCCEEDED(getFactory(IID_PPV_ARGS(&factory))) && SUCCEEDED(factory->CreateQueue(&desc, IID_PPV_ARGS(&queue))) &&
					SUCCEEDED(factory->OpenFile(path.c_str(), IID_PPV_ARGS(&file))) && SUCCEEDED(factory->CreateStatusArray(1, nullptr, IID_PPV_ARGS(&status))), "DirectStorage starts"))
				return;
			for (uint32_t page = 0; page < kPages; ++page) {
				// The file's pages in reverse, so that a transfer that ignores the destination offset shows.
				DSTORAGE_REQUEST request{};
				request.Options.SourceType = DSTORAGE_REQUEST_SOURCE_FILE;
				request.Options.DestinationType = DSTORAGE_REQUEST_DESTINATION_BUFFER;
				request.Source.File.Source = file.Get();
				request.Source.File.Offset = (kPages - 1 - page) * kPage;
				request.Source.File.Size = static_cast<uint32_t>(kPage);
				request.UncompressedSize = static_cast<uint32_t>(kPage);
				request.Destination.Buffer.Resource = rhi::dx12::get_resource(pool.buffer.Get());
				request.Destination.Buffer.Offset = page * kPage;
				request.Destination.Buffer.Size = static_cast<uint32_t>(kPage);
				queue->EnqueueRequest(&request);
			}
			queue->EnqueueStatus(status.Get(), 0);
			queue->Submit();
			const auto start = Clock::now();
			while (!status->IsComplete(0) && Ms(Clock::now() - start) < 10000.0) std::this_thread::sleep_for(std::chrono::milliseconds(1));
			if (Expect(status->IsComplete(0) && SUCCEEDED(status->GetHResult(0)), "DirectStorage writes a reserved buffer")) {
				const auto data = Readback<uint32_t>(c, pool.buffer.Get(), 0, contents.size());
				bool ok = data.size() == contents.size();
				for (size_t i = 0; ok && i < data.size(); ++i) ok = data[i] == contents[(kPages - 1 - i * 4 / kPage) * (kPage / 4) + i % (kPage / 4)];
				Expect(ok, "the pages arrive intact, across a slab border too");
				std::printf("dstorage: %u pages %s\n", kPages, ok ? "intact" : "DIFFER");
			}
			queue->Close();
			for (uint32_t slab : { 0u, 1u }) (void)UnmapSlab(c, pool, slab);
		}
		std::error_code ignored;
		std::filesystem::remove(path, ignored);
#else
		std::puts("dstorage: skipped, not built with it");
#endif
	}

	// ---------------------------------------------------------------------------------------------------------------
	// A wavy sheet over the unit square of 64 x 32 clusters with 128 triangles each.
	struct ClusterScene {
		static constexpr uint32_t kColumns = 64, kRows = 32, kQuads = 8, kCount = kColumns * kRows;
		rhi::Resource args;
		uint64_t slot = 0;  // bytes kept for one cluster: the largest, rounded up to 1 KiB
	};
	rhi::RayTracingClusterTriangleInputsDesc ClusterInputs(uint32_t count) {
		rhi::RayTracingClusterTriangleInputsDesc inputs{};
		inputs.maxClusterTriangleCount = 128;
		inputs.maxClusterVertexCount = 81;
		inputs.maxTotalTriangleCount = 128 * count;
		inputs.maxTotalVertexCount = 81 * count;
		return inputs;
	}
	// Runs one batched operation with its scratch in a buffer of its own.
	bool RunRtas(Context& c, const rhi::RayTracingRtasOperationInputs& inputs, rhi::RayTracingRtasOperationDesc desc) {
		rhi::RayTracingRtasPrebuildInfo prebuild{};
		if (!Check(c.device->GetRayTracingAccelerationStructureOperationPrebuildInfo(inputs, prebuild), "RTAS prebuild")) return false;
		rhi::Resource scratch = MakeUav(c, std::max<uint64_t>(prebuild.scratchDataSizeInBytes, 256), "RTAS scratch");
		desc.inputs = inputs;
		desc.batched.scratchData = { scratch.GetHandle(), 0 };
		return Submit(c, [&](rhi::CommandList& list) { list.ExecuteIndirectRtasOperations(&desc, 1); });
	}
	rhi::RayTracingRtasOperationInputs ClasInputs(const rhi::RayTracingClusterTriangleInputsDesc& triangles, rhi::RayTracingRtasOperationMode mode, uint32_t count) {
		rhi::RayTracingRtasOperationInputs inputs{};
		inputs.operationType = rhi::RayTracingRtasOperationType::BuildTriangleCluster;
		inputs.operationMode = mode;
		inputs.flags = rhi::RTASBuild_PreferFastTrace;
		inputs.maxAccelerationStructureCount = count;
		inputs.triangleClusters = &triangles;
		return inputs;
	}
	constexpr uint64_t kArgBytes = sizeof(rhi::PackedDxr2ClusterBuildTriangleInfo);

	ClusterScene MakeClusterScene(Context& c) {
		ClusterScene scene;
		constexpr uint32_t q = ClusterScene::kQuads;
		std::vector<float> positions;
		std::vector<uint8_t> indices;
		for (uint32_t cluster = 0; cluster < ClusterScene::kCount; ++cluster)
			for (uint32_t v = 0; v <= q; ++v)
				for (uint32_t u = 0; u <= q; ++u) {
					const float x = (static_cast<float>(cluster % ClusterScene::kColumns) + static_cast<float>(u) / q) / ClusterScene::kColumns;
					const float y = (static_cast<float>(cluster / ClusterScene::kColumns) + static_cast<float>(v) / q) / ClusterScene::kRows;
					positions.insert(positions.end(), { x, y, 0.05f * std::sin(x * 40.0f) * std::cos(y * 33.0f) });
				}
		for (uint32_t v = 0; v < q; ++v)
			for (uint32_t u = 0; u < q; ++u) {
				const uint8_t a = static_cast<uint8_t>(v * (q + 1) + u), b = static_cast<uint8_t>(a + 1), d = static_cast<uint8_t>(a + q + 1), e = static_cast<uint8_t>(d + 1);
				indices.insert(indices.end(), { a, b, e, a, e, d });
			}
		rhi::Resource vertexBuffer = MakeUpload(c, positions, "cluster vertices"), indexBuffer = MakeUpload(c, indices, "cluster indices");
		std::vector<rhi::PackedDxr2ClusterBuildTriangleInfo> args(ClusterScene::kCount);
		for (uint32_t i = 0; i < args.size(); ++i) {
			args[i].clusterID = i;
			args[i].triangleCount = 128;
			args[i].uniqueVertexIndexCount = 81;
			args[i].baseGeometryIndexAndFlags = rhi::PackDxr2ClusterGeometryIndexAndFlags(0, rhi::RTClusterGeometry_Opaque);
			args[i].vertexBufferStride = 12;
			args[i].indexBufferStride = 1;
			args[i].vertexBuffer = Va(c, vertexBuffer, i * 81ull * 12);
			args[i].indexBuffer = Va(c, indexBuffer);
		}
		scene.args = MakeUpload(c, args, "cluster args");
		const auto triangles = ClusterInputs(ClusterScene::kCount);
		rhi::Resource sizes = MakeUav(c, ClusterScene::kCount * 8, "cluster sizes");
		rhi::RayTracingRtasOperationDesc desc{};
		desc.batched.dstSizesArray = { sizes.GetHandle(), 0, ClusterScene::kCount * 8, 8 };
		desc.batched.srcInfosArray = { scene.args.GetHandle(), 0, args.size() * kArgBytes, kArgBytes };
		if (!RunRtas(c, ClasInputs(triangles, rhi::RayTracingRtasOperationMode::ComputeSizes, ClusterScene::kCount), desc)) return {};
		for (const uint64_t size : Readback<uint64_t>(c, sizes, 0, ClusterScene::kCount)) scene.slot = std::max(scene.slot, size & 0xFFFFFFFFull);
		scene.slot = (scene.slot + 1023) & ~1023ull;
		return scene;
	}

	bool BuildClas(Context& c, const ClusterScene& scene, uint32_t first, const std::vector<uint64_t>& destinations) {
		const uint32_t count = static_cast<uint32_t>(destinations.size());
		const auto triangles = ClusterInputs(count);
		rhi::Resource where = MakeUpload(c, destinations, "CLAS destinations");
		rhi::RayTracingRtasOperationDesc desc{};
		desc.batched.dstAddressesArray = { where.GetHandle(), 0, count * 8ull, 8 };
		desc.batched.srcInfosArray = { scene.args.GetHandle(), first * kArgBytes, count * kArgBytes, kArgBytes };
		return RunRtas(c, ClasInputs(triangles, rhi::RayTracingRtasOperationMode::ExplicitDestinations, count), desc);
	}
	bool MoveClas(Context& c, uint64_t slot, const std::vector<uint64_t>& from, const std::vector<uint64_t>& to) {
		const uint32_t count = static_cast<uint32_t>(from.size());
		rhi::RayTracingClusterMovesDesc moves{};
		moves.type = rhi::RayTracingClusterAccelerationStructureType::TriangleCluster;
		moves.noMoveOverlap = true;
		moves.maxMovedBytes = count * slot;
		rhi::RayTracingRtasOperationInputs inputs{};
		inputs.operationType = rhi::RayTracingRtasOperationType::MoveObjects;
		inputs.operationMode = rhi::RayTracingRtasOperationMode::ExplicitDestinations;
		inputs.maxAccelerationStructureCount = count;
		inputs.moveObjects = &moves;
		rhi::Resource where = MakeUpload(c, to, "move destinations"), what = MakeUpload(c, from, "move sources");
		rhi::RayTracingRtasOperationDesc desc{};
		desc.batched.dstAddressesArray = { where.GetHandle(), 0, count * 8ull, 8 };
		desc.batched.srcInfosArray = { what.GetHandle(), 0, count * 8ull, 8 };
		return RunRtas(c, inputs, desc);
	}
	rhi::RayTracingRtasOperationInputs BlasInputs(const rhi::RayTracingClusterBottomLevelInputsDesc& bottom) {
		rhi::RayTracingRtasOperationInputs inputs{};
		inputs.operationType = rhi::RayTracingRtasOperationType::BuildClustersBottomLevel;
		inputs.maxAccelerationStructureCount = 1;
		inputs.flags = rhi::RTASBuild_PreferFastTrace;
		inputs.clustersBottomLevel = &bottom;
		return inputs;
	}
	constexpr rhi::RayTracingClusterBottomLevelInputsDesc kBottom{ ClusterScene::kCount, ClusterScene::kCount };
	uint64_t BlasBytes(Context& c) {
		rhi::RayTracingRtasPrebuildInfo prebuild{};
		return Check(c.device->GetRayTracingAccelerationStructureOperationPrebuildInfo(BlasInputs(kBottom), prebuild), "BLAS prebuild") ? prebuild.resultDataMaxSizeInBytes : 0;
	}
	uint64_t BuildBlas(Context& c, const std::vector<uint64_t>& clusters, rhi::Resource storage, uint64_t offset) {
		rhi::Resource list = MakeUpload(c, clusters, "BLAS clusters");
		const std::vector<rhi::PackedRayTracingClusterBuildBottomLevelInfo> args = { { static_cast<uint32_t>(clusters.size()), 8, Va(c, list) } };
		rhi::Resource argsBuffer = MakeUpload(c, args, "BLAS args"), address = MakeUav(c, 8, "BLAS address"), size = MakeUav(c, 8, "BLAS size");
		rhi::RayTracingRtasOperationDesc desc{};
		desc.batched.dstImplicitData = { storage.GetHandle(), offset };
		desc.batched.dstAddressesArray = { address.GetHandle(), 0, 8, 8 };
		desc.batched.dstSizesArray = { size.GetHandle(), 0, 8, 8 };
		desc.batched.srcInfosArray = { argsBuffer.GetHandle(), 0, sizeof(args[0]), sizeof(args[0]) };
		if (!RunRtas(c, BlasInputs(kBottom), desc)) return 0;
		const auto out = Readback<uint64_t>(c, address, 0, 1);
		return out.empty() ? 0 : out[0];
	}
	// A top level over one instance. Returns the scene's descriptor.
	uint32_t MakeTlas(Context& c, uint64_t blas, std::vector<rhi::AccelerationStructurePtr>& keep) {
		std::vector<rhi::PackedRayTracingInstanceDesc> instances(1);
		std::memset(instances.data(), 0, sizeof(instances[0]));
		instances[0].transform[0][0] = instances[0].transform[1][1] = instances[0].transform[2][2] = 1.0f;
		instances[0].instanceIDAndMask = 0xFFu << 24;
		instances[0].accelerationStructureDeviceAddress = blas;
		rhi::Resource instanceBuffer = MakeUpload(c, instances, "instances");
		rhi::RayTracingGeometryDesc geometry{};
		geometry.type = rhi::RayTracingGeometryType::Instances;
		geometry.instances.instanceBuffer = { instanceBuffer.GetHandle(), 0, sizeof(instances[0]) };
		geometry.instances.stride = sizeof(instances[0]);
		geometry.instances.count = 1;
		rhi::AccelerationStructureBuildInputs inputs{};
		inputs.type = rhi::RayTracingAccelerationStructureType::TopLevel;
		inputs.flags = rhi::RTASBuild_PreferFastTrace;
		inputs.geometries = { &geometry, 1 };
		rhi::AccelerationStructurePrebuildInfo prebuild{};
		if (!Check(c.device->GetAccelerationStructurePrebuildInfo(inputs, prebuild), "TLAS prebuild")) return 0;
		rhi::Resource storage = MakeBuffer(c, prebuild.resultDataMaxSizeInBytes, rhi::HeapType::DeviceLocal, kAsFlags, "TLAS");
		rhi::Resource scratch = MakeUav(c, prebuild.scratchDataSizeInBytes, "TLAS scratch");
		rhi::AccelerationStructureDesc desc{};
		desc.type = rhi::RayTracingAccelerationStructureType::TopLevel;
		desc.storage = storage.GetHandle();
		desc.sizeBytes = prebuild.resultDataMaxSizeInBytes;
		desc.flags = rhi::RTASBuild_PreferFastTrace;
		rhi::AccelerationStructurePtr tlas;
		if (!Check(c.device->CreateAccelerationStructure(desc, tlas), "TLAS")) return 0;
		rhi::AccelerationStructureBuildDesc build{};
		build.mode = rhi::RayTracingAccelerationStructureBuildMode::Build;
		build.destination = tlas->GetHandle();
		build.inputs = inputs;
		build.scratch = { scratch.GetHandle(), 0, prebuild.scratchDataSizeInBytes };
		if (!Submit(c, [&](rhi::CommandList& list) { list.BuildAccelerationStructures(&build, 1); })) return 0;
		rhi::SrvDesc view{};
		view.dimension = rhi::SrvDim::AccelerationStruct;
		view.accel.deviceAddress = 0;
		view.accel.address = {};
		view.accel.partitioned = false;
		view.accel.accelerationStructure = tlas->GetHandle();
		if (!Check(c.device->CreateShaderResourceView({ c.heap->GetHandle(), c.nextSlot }, {}, view), "scene view")) return 0;
		keep.push_back(std::move(tlas));
		return c.nextSlot++;
	}
	constexpr uint32_t kSide = 1024;
	std::vector<uint32_t> Trace(Context& c, uint32_t scene, rhi::Resource image, uint32_t imageUav) {
		const uint32_t constants[5] = { scene, imageUav, 0, kSide, 1 };
		if (!Submit(c, [&](rhi::CommandList& list) { Dispatch(list, c.trace, constants, kSide / 8, kSide / 8); })) return {};
		return Readback<uint32_t>(c, image, 0, kSide * kSide * 4);
	}

	void RunClusters(Context& c, uint32_t timingRounds) {
		if (!c.rt.clusterAccelerationStructure) {
			std::puts("clusters: skipped, no cluster acceleration structures (driver, Developer Mode or runtime)");
			return;
		}
		const ClusterScene scene = MakeClusterScene(c);
		if (!Expect(scene.slot != 0, "cluster sizes")) return;
		constexpr uint32_t kCount = ClusterScene::kCount;
		constexpr uint64_t kSlab = 4 * kMiB;
		const uint32_t perSlab = static_cast<uint32_t>(kSlab / scene.slot), clusterSlabs = (kCount + perSlab - 1) / perSlab;
		const uint64_t blasBytes = BlasBytes(c);
		const uint32_t blasSlabs = static_cast<uint32_t>((blasBytes + kSlab - 1) / kSlab);
		std::printf("clusters: %u of up to %llu bytes in %u slabs, bottom level %llu bytes\n", kCount, scene.slot, clusterSlabs, blasBytes);
		std::vector<rhi::AccelerationStructurePtr> keep;
		rhi::Resource image = MakeUav(c, kSide * kSide * 16ull, "image");
		const uint32_t imageUav = RawUav(c, image, kSide * kSide * 16ull);

		// The reference: buffers of their own.
		rhi::Resource plain = MakeBuffer(c, clusterSlabs * kSlab, rhi::HeapType::DeviceLocal, kAsFlags, "plain clusters");
		rhi::Resource plainBlas = MakeBuffer(c, blasBytes, rhi::HeapType::DeviceLocal, kAsFlags, "plain bottom level");
		const auto places = [&](rhi::Resource buffer, uint32_t firstSlab, uint32_t first, uint32_t count) {
			std::vector<uint64_t> at(count);
			for (uint32_t i = 0; i < count; ++i) at[i] = Va(c, buffer, (firstSlab + (first + i) / perSlab) * kSlab + (first + i) % perSlab * scene.slot);
			return at;
		};
		const auto plainPlaces = places(plain, 0, 0, kCount);
		if (!BuildClas(c, scene, 0, plainPlaces)) return;
		const uint64_t plainAddress = BuildBlas(c, plainPlaces, plainBlas, 0);
		if (!Expect(plainAddress != 0, "reference bottom level")) return;
		const uint32_t plainScene = MakeTlas(c, plainAddress, keep);
		const auto reference = Trace(c, plainScene, image, imageUav);
		size_t hits = 0;
		for (size_t i = 0; i < reference.size(); i += 4) hits += reference[i] != 0;
		std::printf("clusters: %zu of %u rays hit the sheet\n", hits, kSide * kSide);  // slanted rays near the border miss it
		if (!Expect(hits > kSide * kSide / 2, "the reference image hits the sheet")) return;

		// Slabs [0, n) clusters, [n, 2n) where the first slab's clusters move, then the bottom level. The rest stays without memory.
		SlabPool pool = MakePool(c, kSlab, clusterSlabs * 2 + blasSlabs + 4, kAsFlags, "cluster pool");
		if (!pool.buffer) return;
		const uint32_t moveSlab = clusterSlabs, blasSlab = clusterSlabs * 2;
		for (uint32_t i = 0; i < clusterSlabs; ++i)
			if (!MapSlab(c, pool, clusterSlabs - 1 - i, MakeHeap(c, kSlab))) return;
		for (uint32_t i = 0; i < blasSlabs; ++i)
			if (!MapSlab(c, pool, blasSlab + i, MakeHeap(c, kSlab))) return;
		if (!Check(c.device->WaitIdle(), "WaitIdle")) return;
		auto at = places(pool.buffer.Get(), 0, 0, kCount);
		if (!BuildClas(c, scene, 0, at)) return;
		const auto check = [&](const char* what) {
			const uint64_t blas = BuildBlas(c, at, pool.buffer.Get(), blasSlab * kSlab);
			if (!Expect(blas != 0, "bottom level in reserved memory")) return 0u;
			const uint32_t view = MakeTlas(c, blas, keep);
			const bool same = Trace(c, view, image, imageUav) == reference;
			Expect(same, what);
			std::printf("clusters: %s: %s\n", what, same ? "same image" : "DIFFERS");
			return same ? view : 0u;
		};
		const uint32_t reservedScene = check("clusters and bottom level in reserved memory");
		if (!reservedScene) return;

		if (timingRounds) {
			rhi::QueryPoolPtr queries;
			if (!Check(c.device->CreateQueryPool({ .type = rhi::QueryType::Timestamp, .count = 4 }, queries), "query pool")) return;
			rhi::Resource ticks = MakeBuffer(c, 32, rhi::HeapType::Readback, {}, "ticks");
			std::vector<double> times[2];
			for (uint32_t round = 0; round < timingRounds; ++round) {
				Submit(c, [&](rhi::CommandList& list) {
					for (uint32_t k = 0; k < 2; ++k) {
						const uint32_t which = (k + round) % 2;
						const uint32_t constants[5] = { which ? reservedScene : plainScene, imageUav, 0, kSide, round };
						list.WriteTimestamp(queries->GetHandle(), which * 2, rhi::Stage::Bottom);
						for (int repeat = 0; repeat < 4; ++repeat) {
							Dispatch(list, c.trace, constants, kSide / 8, kSide / 8);
							GlobalBarrier(list, image);
						}
						list.WriteTimestamp(queries->GetHandle(), which * 2 + 1, rhi::Stage::Bottom);
					}
					list.ResolveQueryData(queries->GetHandle(), 0, 4, ticks.GetHandle(), 0);
				});
				uint64_t* mapped = nullptr;
				ticks.Map(reinterpret_cast<void**>(&mapped), 0, 32);
				for (int i = 0; i < 2 && mapped; ++i) times[i].push_back(TicksToMs(c, mapped[i * 2 + 1] - mapped[i * 2]));
				ticks.Unmap(0, 0);
			}
			const double plainMs = Percentile(times[0], 0.5), reservedMs = Percentile(times[1], 0.5);
			std::printf("trace: 4 x 1024 x 1024 rays, own buffers %.3f ms (10-90 %% %.3f to %.3f), reserved %.3f ms (%.3f to %.3f), %+.2f %%\n", plainMs, Percentile(times[0], 0.1),
				Percentile(times[0], 0.9), reservedMs, Percentile(times[1], 0.1), Percentile(times[1], 0.9), (reservedMs / plainMs - 1.0) * 100.0);
		}

		// The first slab's clusters move to a new slab. Then the bottom level is built from their new places, and the old slab,
		// which nothing reads any more, loses its memory.
		if (!MapSlab(c, pool, moveSlab, MakeHeap(c, kSlab)) || !Check(c.device->WaitIdle(), "WaitIdle")) return;
		const uint32_t movedCount = std::min(perSlab, kCount);
		const std::vector<uint64_t> from(at.begin(), at.begin() + movedCount);
		const auto to = places(pool.buffer.Get(), moveSlab, 0, movedCount);
		if (!MoveClas(c, scene.slot, from, to)) return;
		std::copy(to.begin(), to.end(), at.begin());
		if (!check("clusters moved to another slab")) return;
		rhi::HeapPtr old = UnmapSlab(c, pool, 0);
		old.Reset();
		if (!check("the old slab without memory")) return;

		// The slab gets other memory, and its clusters are built there again.
		if (!MapSlab(c, pool, 0, MakeHeap(c, kSlab)) || !Check(c.device->WaitIdle(), "WaitIdle") || !BuildClas(c, scene, 0, from)) return;
		std::copy(from.begin(), from.end(), at.begin());
		if (!check("the slab mapped again and its clusters rebuilt")) return;
		for (uint32_t slab = 0; slab < pool.heaps.size(); ++slab)
			if (pool.heaps[slab]) (void)UnmapSlab(c, pool, slab);
	}

	// ---------------------------------------------------------------------------------------------------------------
	uint64_t Usage(Context& c) {
		rhi::VideoMemoryInfo info{};
		(void)c.device->QueryVideoMemoryInfo(0, rhi::MemorySegmentGroup::Local, info);
		return info.currentUsageBytes;
	}
	void RunMemory(Context& c) {
		constexpr uint32_t kSlabs = 16;
		constexpr uint64_t kSlab = 16 * kMiB;
		Check(c.device->WaitIdle(), "WaitIdle");
		const uint64_t start = Usage(c);
		const auto step = [&](const char* what) { std::printf("memory: %-34s %+.1f MiB\n", what, (static_cast<double>(Usage(c)) - static_cast<double>(start)) / kMiB); };
		SlabPool limit = MakePool(c, kSlab, 128, rhi::RF_AllowUnorderedAccess, "2 GiB of addresses");
		step("2 GiB reserved buffer made");
		for (uint32_t i = 0; i < kSlabs; ++i) limit.heaps[i] = MakeHeap(c, kSlab);
		step("16 heaps of 16 MiB made");
		for (uint32_t i = 0; i < kSlabs; ++i) Check(Tiles(c.queue, limit, i, limit.heaps[i]->GetHandle()), "map");
		Check(c.device->WaitIdle(), "WaitIdle");
		step("mapped");
		for (uint32_t i = 0; i < kSlabs; ++i) Check(Tiles(c.queue, limit, i, {}), "unmap");
		Check(c.device->WaitIdle(), "WaitIdle");
		step("unmapped");
		const uint64_t before = Usage(c);
		const auto t0 = Clock::now();
		for (uint32_t i = 0; i < kSlabs; ++i) limit.heaps[i].Reset();
		const double freeMs = Ms(Clock::now() - t0);
		double gone = -1.0;
		while (Ms(Clock::now() - t0) < 2000.0) {
			if (Usage(c) + kSlabs * kSlab <= before + kMiB) {
				gone = Ms(Clock::now() - t0);
				break;
			}
			std::this_thread::sleep_for(std::chrono::microseconds(200));
		}
		step("heaps freed");
		std::printf("memory: freeing 16 heaps took %.2f ms, the usage fell after %.2f ms (-1: not within 2 s)\n", freeMs, gone);
	}

	// ---------------------------------------------------------------------------------------------------------------
	// Frames of a pass on the graphics queue, two in flight so that the queue never runs dry, while a worker does something.
	struct FrameTimes {
		std::vector<double> gpu, cpu;  // the time from one frame's end to the next one's, and of one turn of the loop
	};
	FrameTimes RunFrames(Context& c, uint32_t srv, uint32_t uav, uint32_t bytes, uint32_t loads, const std::function<void()>& work) {
		constexpr uint32_t kMax = 4000;
		rhi::QueryPoolPtr queries;
		rhi::ResourcePtr ticks;
		rhi::TimelinePtr done;
		struct Frame { rhi::CommandAllocatorPtr allocator; rhi::CommandListPtr list; } frames[2];
		if (!Check(c.device->CreateQueryPool({ .type = rhi::QueryType::Timestamp, .count = kMax }, queries), "query pool") ||
			!Check(c.device->CreateCommittedResource(rhi::helpers::ResourceDesc::Buffer(rhi::ContentLifetime::Transient, kMax * 8, rhi::HeapType::Readback, {}, "ticks"), ticks), "ticks") ||
			!Check(c.device->CreateTimeline(done), "timeline"))
			return {};
		for (auto& frame : frames)
			if (!Check(c.device->CreateCommandAllocator(rhi::QueueKind::Graphics, frame.allocator), "allocator") || !Check(c.device->CreateCommandList(rhi::QueueKind::Graphics, frame.allocator.Get(), frame.list), "list"))
				return {};
		FrameTimes out;
		std::atomic<bool> finished = false;
		std::thread worker([&] {
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
			work();
			std::this_thread::sleep_for(std::chrono::milliseconds(8));
			finished = true;
		});
		uint32_t count = 0;
		auto last = Clock::now();
		for (; count < kMax && !finished; ++count) {
			Frame& frame = frames[count % 2];
			if (count >= 2) {
				(void)done->HostWait(count - 1);
				frame.list->Recycle(frame.allocator.Get());
			}
			rhi::CommandList list = frame.list.Get();
			list.SetDescriptorHeaps(c.heap->GetHandle(), c.samplers->GetHandle());
			list.BindLayout(c.layout->GetHandle());
			const uint32_t constants[5] = { srv, uav, bytes, loads, count };
			Dispatch(list, c.readRandom, constants, 1024, 1);
			list.WriteTimestamp(queries->GetHandle(), count, rhi::Stage::Bottom);
			list.End();
			const rhi::CommandList lists[] = { list };
			const rhi::TimelinePoint signal{ done->GetHandle(), count + 1ull };
			if (!Check(c.queue.Submit(lists, { .signals = { &signal, 1 } }), "frame")) break;
			const auto now = Clock::now();
			if (count > 4) out.cpu.push_back(Ms(now - last));
			last = now;
		}
		worker.join();
		Check(c.device->WaitIdle(), "WaitIdle");
		Submit(c, [&](rhi::CommandList& list) { list.ResolveQueryData(queries->GetHandle(), 0, count, ticks->GetHandle(), 0); });
		uint64_t* mapped = nullptr;
		ticks->Map(reinterpret_cast<void**>(&mapped), 0, count * 8ull);
		for (uint32_t i = 5; mapped && i < count; ++i) out.gpu.push_back(TicksToMs(c, mapped[i] - mapped[i - 1]));
		ticks->Unmap(0, 0);
		return out;
	}
	void PrintFrames(const FrameTimes& frames) {
		std::printf(" | frames %zu: gpu median %.2f p99 %.2f longest %.2f, cpu median %.2f longest %.2f ms\n", frames.gpu.size(), Percentile(frames.gpu, 0.5), Percentile(frames.gpu, 0.99),
			Percentile(frames.gpu, 1.0), Percentile(frames.cpu, 0.5), Percentile(frames.cpu, 1.0));
	}

	void RunMapTiming(Context& c) {
		constexpr uint64_t kPassBytes = 64 * kMiB;
		rhi::Resource data = MakeUav(c, kPassBytes, "pass data"), sums = MakeUav(c, 4096, "pass sums");
		const uint32_t srv = RawSrv(c, data, kPassBytes), uav = RawUav(c, sums, 4096);
		constexpr uint32_t kLoads = 384;
		constexpr uint32_t kRepeats = 12;
		const auto frames = [&](const std::function<void()>& work) { return RunFrames(c, srv, uav, static_cast<uint32_t>(kPassBytes), kLoads, work); };
		std::printf("map: %-44s", "nothing (the frames alone)");
		PrintFrames(frames([] { std::this_thread::sleep_for(std::chrono::milliseconds(200)); }));

		const auto pause = [] { std::this_thread::sleep_for(std::chrono::milliseconds(5)); };
		std::vector<rhi::HeapPtr> heaps;
		for (int i = 0; i < 16; ++i) heaps.push_back(MakeHeap(c, 16 * kMiB));
		SlabPool pool = MakePool(c, 16 * kMiB, 128, rhi::RF_AllowUnorderedAccess, "timing pool");
		const auto measure = [&](rhi::QueueKind kind, const char* queueName, uint32_t slabs, uint64_t slabBytes, uint32_t firstSlab, const char* note) {
			rhi::Queue queue = c.device->GetQueue(kind);
			rhi::TimelinePtr passed;
			if (!Check(c.device->CreateTimeline(passed), "timeline")) return;
			std::vector<double> calls[2], ready[2];
			uint64_t value = 0;
			const auto update = [&](bool map) {
				const auto t0 = Clock::now();
				for (uint32_t i = 0; i < slabs; ++i)
					Check(queue.UpdateBufferTiles({ pool.buffer->GetHandle(), firstSlab * 16 * kMiB + i * slabBytes, slabBytes, map ? heaps[i]->GetHandle() : rhi::HeapHandle{}, 0 }), "tiles");
				const auto t1 = Clock::now();
				Check(queue.Signal({ passed->GetHandle(), ++value }), "signal");
				(void)passed->HostWait(value);
				calls[map].push_back(Ms(t1 - t0));
				ready[map].push_back(Ms(Clock::now() - t0));
				pause();
			};
			const FrameTimes times = frames([&] {
				for (uint32_t repeat = 0; repeat < kRepeats; ++repeat) {
					update(true);
					update(false);
				}
			});
			std::printf("map: %-7s %2u x %2llu MiB%s: calls %.3f (max %.3f), ready %.3f (max %.3f); unmap calls %.3f, passed %.3f ms", queueName, slabs, slabBytes / kMiB, note, Percentile(calls[1], 0.5),
				Percentile(calls[1], 1.0), Percentile(ready[1], 0.5), Percentile(ready[1], 1.0), Percentile(calls[0], 0.5), Percentile(ready[0], 0.5));
			PrintFrames(times);
		};
		const std::pair<rhi::QueueKind, const char*> queues[] = { { rhi::QueueKind::Copy, "copy" }, { rhi::QueueKind::Compute, "compute" }, { rhi::QueueKind::Graphics, "direct" } };
		for (const auto& [kind, name] : queues)
			for (const uint64_t slabBytes : { 4 * kMiB, 16 * kMiB })
				for (const uint32_t slabs : { 1u, 4u, 16u }) measure(kind, name, slabs, slabBytes, 0, "");

		// The same with 100 slabs of 4 MiB in the buffer already.
		std::vector<rhi::HeapPtr> many;
		for (uint32_t i = 0; i < 100; ++i) {
			many.push_back(MakeHeap(c, 4 * kMiB));
			Check(c.queue.UpdateBufferTiles({ pool.buffer->GetHandle(), 32 * 16 * kMiB + i * 4 * kMiB, 4 * kMiB, many.back()->GetHandle(), 0 }), "map");
		}
		Check(c.device->WaitIdle(), "WaitIdle");
		for (const auto& [kind, name] : queues)
			for (const uint32_t slabs : { 1u, 16u }) measure(kind, name, slabs, 16 * kMiB, 0, ", 100 there");
		Check(c.queue.UpdateBufferTiles({ pool.buffer->GetHandle(), 32 * 16 * kMiB, 400 * kMiB, {}, 0 }), "unmap");
		Check(c.device->WaitIdle(), "WaitIdle");
		many.clear();

		// Making and freeing the heaps.
		for (const uint64_t bytes : { 4 * kMiB, 16 * kMiB })
			for (const bool zeroed : { true, false }) {
				std::vector<double> make, drop;
				const FrameTimes times = frames([&] {
					for (uint32_t repeat = 0; repeat < kRepeats; ++repeat) {
						const auto t0 = Clock::now();
						rhi::HeapPtr heap = MakeHeap(c, bytes, zeroed);
						make.push_back(Ms(Clock::now() - t0));
						pause();
						const auto t1 = Clock::now();
						heap.Reset();
						drop.push_back(Ms(Clock::now() - t1));
						pause();
					}
				});
				std::printf("heap: %2llu MiB, %s: made in %.3f (max %.3f), freed in %.3f (max %.3f) ms", bytes / kMiB, zeroed ? "zeroed" : "not zeroed", Percentile(make, 0.5), Percentile(make, 1.0),
					Percentile(drop, 0.5), Percentile(drop, 1.0));
				PrintFrames(times);
			}
	}

	bool CreatePipelines(Context& c) {
		rhi::PushConstantRangeDesc push{};
		push.visibility = rhi::ShaderStage::All;
		push.num32BitValues = 5;
		if (!Check(c.device->CreatePipelineLayout(rhi::PipelineLayoutDesc{ .ranges = {}, .pushConstants = { &push, 1 }, .staticSamplers = {}, .flags = rhi::PF_None }, c.layout), "CreatePipelineLayout")) return false;
		const auto make = [&](const void* code, size_t bytes, const char* entry, rhi::PipelinePtr& out) {
			rhi::SubobjLayout layout{ c.layout->GetHandle() };
			rhi::SubobjShader cs{ rhi::ShaderStage::Compute, rhi::ShaderBinary{ code, static_cast<uint32_t>(bytes) }, entry };
			rhi::PipelineStreamItem items[] = { rhi::Make(layout), rhi::Make(cs) };
			return Check(c.device->CreatePipeline(items, 2, out), entry);
		};
		return make(g_CSFill, sizeof(g_CSFill), "CSFill", c.fill) && make(g_CSReadRandom, sizeof(g_CSReadRandom), "CSReadRandom", c.readRandom) &&
			make(g_CSReadBlocks, sizeof(g_CSReadBlocks), "CSReadBlocks", c.readBlocks) &&
			make(g_CSReadLinear, sizeof(g_CSReadLinear), "CSReadLinear", c.readLinear) &&
			(!c.rt.clusterAccelerationStructure || make(g_CSTrace, sizeof(g_CSTrace), "CSTrace", c.trace));
	}

	UINT64 MessageCount(ID3D12Device* device) {
		Microsoft::WRL::ComPtr<ID3D12InfoQueue> queue;
		return device && SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&queue))) ? queue->GetNumStoredMessagesAllowedByRetrievalFilter() : 0;
	}
	// Prints what the debug layer said since a message; true when it warned, too: a silent layer is what the timing run waits for.
	bool DebugLayerSpoke(ID3D12Device* device, UINT64 first) {
		Microsoft::WRL::ComPtr<ID3D12InfoQueue> queue;
		if (!device || FAILED(device->QueryInterface(IID_PPV_ARGS(&queue)))) {
			std::fputs("D3D12 InfoQueue unavailable\n", stderr);
			return true;
		}
		bool spoke = false;
		const UINT64 count = queue->GetNumStoredMessagesAllowedByRetrievalFilter();
		for (UINT64 i = first; i < count; ++i) {
			SIZE_T bytes = 0;
			if (FAILED(queue->GetMessage(i, nullptr, &bytes)) || bytes == 0) continue;
			std::vector<std::byte> storage(bytes);
			auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
			if (FAILED(queue->GetMessage(i, message, &bytes)) || message->Severity > D3D12_MESSAGE_SEVERITY_WARNING) continue;
			// 989: CheckFeatureSupport has a newer form.
			if (message->ID == 989) continue;
			spoke = true;
			std::fprintf(stderr, "debug layer, severity %d, id %d: %s\n", message->Severity, message->ID, message->pDescription);
		}
		return spoke;
	}
}

int main(int argc, char** argv) {
	std::setvbuf(stdout, nullptr, _IONBF, 0);
	std::vector<std::string> cases(argv + 1, argv + argc);
	const bool timing = std::any_of(cases.begin(), cases.end(), [](const std::string& name) { return name.ends_with("timing"); });
	if (cases.empty()) cases = { "tiles", "read", "dstorage", "clusters" };
	const auto wants = [&](const char* name) { return std::find(cases.begin(), cases.end(), name) != cases.end(); };

	Context c;
	rhi::DeviceCreateInfo createInfo{};
	createInfo.backend = rhi::Backend::D3D12;
	createInfo.enableDebug = !timing;
	createInfo.enablePreviewRayTracing = true;
	if (!Check(rhi::CreateD3D12Device(createInfo, c.device), "CreateD3D12Device")) return 1;
	ResourceAllocationFeatureInfo allocation{};
	if (!rhi::IsOk(c.device->QueryFeatureInfo(&allocation.header)) || !allocation.reservedBuffers) {
		std::puts("BasicRHID3D12ReservedBufferSmoke: skipped, no reserved buffers");
		return kSkip;
	}
	(void)c.device->QueryFeatureInfo(&c.rt.header);
	ID3D12Device* native = rhi::dx12::get_device(c.device.Get());
	D3D12_FEATURE_DATA_D3D12_OPTIONS options{};
	native->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof(options));
	std::printf("BasicRHID3D12ReservedBufferSmoke: tiled resources tier %d, debug layer %s\n", options.TiledResourcesTier, timing ? "off" : "on");
	c.queue = c.device->GetQueue(rhi::QueueKind::Graphics);
	if (!Check(c.device->CreateCommandAllocator(rhi::QueueKind::Graphics, c.allocator), "allocator") || !Check(c.device->CreateCommandList(rhi::QueueKind::Graphics, c.allocator.Get(), c.list), "list") ||
		!Check(c.device->CreateDescriptorHeap({ .type = rhi::DescriptorHeapType::CbvSrvUav, .capacity = 256, .shaderVisible = true, .debugName = "test heap" }, c.heap), "descriptors") ||
		!Check(c.device->CreateDescriptorHeap({ .type = rhi::DescriptorHeapType::Sampler, .capacity = 1, .shaderVisible = true, .debugName = "test samplers" }, c.samplers), "samplers") || !CreatePipelines(c))
		return 1;
	const UINT64 firstMessage = MessageCount(native);

	// One case at a time, acceleration structures last; nothing further once a case failed.
	const std::pair<const char*, std::function<void()>> all[] = {
		{ "tiles", [&] { RunTiles(c); } },
		{ "read", [&] { RunRead(c, 16 * kMiB, { { "a heap for each 4 MiB", 4 * kMiB, 4 * kMiB, true } }, 16, 2, false); } },
		{ "dstorage", [&] { RunDirectStorage(c); } },
		{ "clusters", [&] { RunClusters(c, 0); } },
		{ "timing", [&] {
			 RunMemory(c);
			 RunMapTiming(c);
			 RunReadTiming(c);
			 RunClusters(c, 60);
		 } },
		{ "readtiming", [&] { RunReadTiming(c); } },
	};
	for (const auto& [name, run] : all) {
		if (!wants(name) || g_failures) continue;
		run();
		Check(c.device->WaitIdle(), "WaitIdle");
		c.keep.clear();
		if (!timing && DebugLayerSpoke(native, firstMessage)) ++g_failures;
		std::printf("%s: %s\n", name, g_failures ? "FAILED" : "ok");
	}
	std::printf("BasicRHID3D12ReservedBufferSmoke: %s\n", g_failures ? "FAILED" : "success");
	return g_failures ? 1 : 0;
}
