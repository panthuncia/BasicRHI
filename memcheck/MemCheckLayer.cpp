#include "rhi_memcheck_layer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <cstddef>
#include <optional>
#include <random>
#include <shared_mutex>
#include <span>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include <fmt/format.h>
#include <spdlog/spdlog.h>

#include "../rhi_allocator.h"
#include "../rhi_helpers.h"
#include "memcheck_hash_spirv.h"

namespace rhi::memcheck {
namespace {

using Clock = std::chrono::steady_clock;

template <class H>
uint64_t KeyOf(const H& handle) noexcept { return (uint64_t(handle.index) << 32) | handle.generation; }

// Lists and queues by handle: a backend may give all of them the same impl.
uint64_t ListKey(const CommandList& list) noexcept { return KeyOf(list.GetHandle()); }
uint64_t QueueKey(const Queue& queue) noexcept { return KeyOf(queue.GetQueueHandle()) ^ (uint64_t(queue.GetKind()) << 62); }

// ---- Hashing. HashWords mirrors memcheck_hash.hlsl bit for bit. ----------------------------------------------------------

constexpr uint32_t Fmix(uint32_t h) noexcept {
	h ^= h >> 16;
	h *= 0x85EBCA6Bu;
	h ^= h >> 13;
	h *= 0xC2B2AE35u;
	h ^= h >> 16;
	return h;
}

constexpr uint32_t Mix2(uint32_t h) noexcept {
	h *= 0x27D4EB2Du;
	h ^= h >> 15;
	h *= 0x165667B1u;
	h ^= h >> 13;
	return h;
}

struct HashAccumulator {
	uint32_t low = 0, high = 0;
	void Add(uint32_t value, uint32_t word) noexcept {
		low += Fmix(value ^ (word * 0x9E3779B9u));
		high += Mix2(value + word * 0x85EBCA77u);
	}
	uint64_t Value() const noexcept { return (uint64_t(high) << 32) | low; }
};

// ---- Guard patterns. Every word is a quiet NaN; every 16th names its owner. -------------------------------------------------

constexpr uint32_t kQuietNaN = 0x7FC00000u;
constexpr uint32_t kOwnerMask = 0x3FFFFFu;
constexpr uint64_t kTileBytes = 4096;
constexpr uint64_t kMaxGuardBytes = 64 * 1024;
constexpr const char* kSelfTestBuffer = "memcheck self-test buffer";

uint32_t PatternWord(uint32_t owner, uint32_t seed, uint32_t side, uint32_t word) noexcept {
	if (word % 16 == 0) return kQuietNaN | (owner & kOwnerMask);
	return kQuietNaN | (Fmix(seed ^ (side * 0x9E3779B9u) ^ (word * 0x85EBCA77u)) & kOwnerMask);
}

uint64_t PatternHash(uint32_t owner, uint32_t seed, uint32_t side, uint32_t words) noexcept {
	HashAccumulator hash;
	for (uint32_t word = 0; word < words; ++word) hash.Add(PatternWord(owner, seed, side, word), word);
	return hash.Value();
}

bool Glob(std::string_view pattern, std::string_view text) noexcept {
	size_t p = 0, t = 0, star = std::string_view::npos, mark = 0;
	const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; };
	while (t < text.size()) {
		if (p < pattern.size() && (pattern[p] == '?' || lower(pattern[p]) == lower(text[t]))) {
			++p;
			++t;
		} else if (p < pattern.size() && pattern[p] == '*') {
			star = p++;
			mark = t;
		} else if (star != std::string_view::npos) {
			p = star + 1;
			t = ++mark;
		} else {
			return false;
		}
	}
	while (p < pattern.size() && pattern[p] == '*') ++p;
	return p == pattern.size();
}

bool AnyGlob(const std::vector<std::string>& patterns, std::string_view text) noexcept {
	return std::ranges::any_of(patterns, [&](const std::string& pattern) { return Glob(pattern, text); });
}

std::string Json(std::string_view text) {
	std::string out = "\"";
	for (const char c : text) {
		switch (c) {
		case '"': out += "\\\""; break;
		case '\\': out += "\\\\"; break;
		case '\n': out += "\\n"; break;
		case '\r': out += "\\r"; break;
		case '\t': out += "\\t"; break;
		default:
			if (static_cast<unsigned char>(c) < 0x20) {
				char buffer[8];
				std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
				out += buffer;
			} else {
				out += c;
			}
		}
	}
	return out + "\"";
}

const char* QueueName(QueueKind kind) noexcept {
	switch (kind) {
	case QueueKind::Graphics: return "graphics";
	case QueueKind::Compute: return "compute";
	case QueueKind::Copy: return "copy";
	}
	return "?";
}

const char* ListKindName(const ListAnnotation* annotation) noexcept {
	if (!annotation) return "unannotated";
	switch (annotation->kind) {
	case ListKind::Passes: return "passes";
	case ListKind::EntryBarriers: return "entry barriers";
	case ListKind::ExternalClient: return "external client";
	case ListKind::Upload: return "upload";
	case ListKind::Relocation: return "relocation";
	case ListKind::Poison: return "poison";
	case ListKind::Readback: return "readback";
	case ListKind::Present: return "present";
	case ListKind::Foreign: return "foreign";
	}
	return "?";
}

// ---- What the layer knows about the device's objects. ------------------------------------------------------------------

struct ResourceInfo {
	ResourceHandle handle{};
	uint64_t id = 0;
	bool texture = false;
	HeapType heapType = HeapType::DeviceLocal;
	ContentLifetime lifetime = ContentLifetime::Unspecified;
	// Hooks::declareFeedback and Hooks::declareOwner.
	bool feedback = false;
	std::string owner;
	uint32_t flags = 0;
	uint64_t bytes = 0;
	Format format = Format::Unknown;
	uint32_t width = 0, height = 0, layers = 1, mips = 1;
	uint64_t heap = 0;
	uint64_t heapOffset = 0;
	bool placed = false;
	std::string name;
	// Content checks (device-local buffers).
	uint32_t viewSlot = 0;
	bool refTried = false;
	std::vector<uint64_t> hashes;
	std::vector<uint8_t> hashValid;
	bool dead = false;
	std::string lastLegalWriter;
	uint64_t lastLegalFrame = 0;
};

struct HeapInfo {
	HeapHandle handle{};
	uint64_t bytes = 0;
	HeapType type = HeapType::DeviceLocal;
	std::string name;
	ResourcePtr guardBuffer;
	bool guardTried = false;
	uint32_t viewSlot = 0;
	// Placed resources by offset, for naming a guard's owner and its neighbours.
	std::map<uint64_t, uint64_t> placed;
};

struct Guard {
	uint64_t id = 0;
	uint64_t heap = 0;
	uint64_t allocOffset = 0, allocBytes = 0;
	uint64_t padOffset = 0, padBytes = 0;
	uint32_t owner = 0, seed = 0;
	uint8_t side = 1;  // 0 before, 1 after
	bool filled = false;
	bool fillPlanned = false;  // a check being prepared fills it: fillValue is not known yet
	uint64_t fillValue = 0;  // the checker submission that fills it
	uint64_t expected = 0;
	uint32_t generation = 0;
};

struct ViewInfo {
	ResourceHandle resource{};
	uint32_t mip = 0, mips = UINT32_MAX, slice = 0, slices = UINT32_MAX;
	bool readOnly = false;
};

enum class EventKind : uint8_t { PassBegin, PassEnd, Write, Resolve, Start, Execute };

struct Event {
	EventKind kind = EventKind::Write;
	bool skipped = false;
	bool texture = false;
	ResourceHandle resource{};
	uint64_t offset = 0, size = UINT64_MAX;
	uint32_t mip = 0, mips = 1, slice = 0, slices = 1;
	uint32_t pass = 0;
	const char* what = "";
	uint64_t secondary = 0;  // ListKey of the secondary list
};

struct ListLog {
	std::shared_ptr<const ListAnnotation> annotation;
	std::vector<Event> events;
	std::string name;
};

struct Finding {
	std::string kind;
	bool error = true;
	uint64_t frame = 0, boundary = 0;
	std::string queue, list, passes, resource, where, detail;
};

// One logical queue. While content checks run, its submissions wait here for the serializer.
struct Op {
	enum class Kind : uint8_t { Submit, Signal, Wait } kind = Kind::Submit;
	std::vector<CommandList> lists;
	std::vector<TimelinePoint> waits, signals;
	uint64_t seq = 0;
	uint64_t laneValue = 0;
	Clock::time_point queued{};
};

struct Lane {
	uint64_t key = 0;
	Queue backend;
	QueueKind kind = QueueKind::Graphics;
	TimelinePtr timeline;
	uint64_t enqueued = 0;
	std::mutex submitMutex;
	std::deque<Op> ops;
};

struct Tile {
	uint32_t viewSlot = 0, byteOffset = 0, words = 0, spare = 0;
};

struct TileRef {
	bool guard = false;
	uint64_t key = 0;
	uint32_t generation = 0;
	uint32_t tile = 0;
};

struct GpuBuffer {
	ResourcePtr resource;
	uint64_t bytes = 0;
	uint32_t viewSlot = 0;
	void* mapped = nullptr;
};

struct Deferred {
	enum class Kind : uint8_t { Buffer, Texture, Heap } kind = Kind::Buffer;
	DeviceDeletionContext context;
	uint64_t handle = 0;
	uint64_t after = 0;  // the checker submission that may still read it (Layer::Destroy)
	// A heap's guard view, destroyed just before the heap.
	std::shared_ptr<ResourcePtr> hold;
};

// The lists a check follows: what may have changed since the previous check.
struct Boundary {
	std::vector<std::shared_ptr<ListLog>> lists;
	QueueKind queue = QueueKind::Graphics;
};

template <class VT>
using Wrapped = WrappedTable<VT>;

template <class VT>
const VT* NextOf(const VT* vt) noexcept { return reinterpret_cast<const Wrapped<VT>*>(vt)->next; }

// Every wrapped table lives here, so BackendTable (rhi_memcheck.h) tells one from a backend's table by its address. There is
// one wrapped table per backend table, a handful in all.
alignas(std::max_align_t) unsigned char g_arenaBytes[64 * 1024];
size_t g_arenaUsed = 0;
std::mutex g_arenaMutex;
const detail::WrapArena g_arena{g_arenaBytes, g_arenaBytes + sizeof(g_arenaBytes)};

template <class VT>
Wrapped<VT>* NewWrapped() {
	std::scoped_lock lock(g_arenaMutex);
	const size_t at = (g_arenaUsed + alignof(Wrapped<VT>) - 1) & ~(alignof(Wrapped<VT>) - 1);
	if (at + sizeof(Wrapped<VT>) > sizeof(g_arenaBytes)) return nullptr;
	g_arenaUsed = at + sizeof(Wrapped<VT>);
	return new (g_arenaBytes + at) Wrapped<VT>();
}

template <class VT>
class WrapSet {
public:
	template <class Fill>
	const VT* Wrap(const VT* next, Fill&& fill) {
		if (!next || BackendTable(next) != next) return next;
		std::scoped_lock lock(m_mutex);
		auto& wrapped = m_byNext[next];
		if (!wrapped) {
			wrapped = NewWrapped<VT>();
			if (!wrapped) {
				// Out of room: the object keeps the backend's table, and the layer does not see its calls.
				spdlog::error("[MEMCHECK] no room for another wrapped table; some objects are not checked");
				m_byNext.erase(next);
				return next;
			}
			wrapped->vt = *next;
			wrapped->next = next;
			fill(wrapped->vt, *next);
		}
		return &wrapped->vt;
	}
private:
	std::mutex m_mutex;
	std::unordered_map<const VT*, Wrapped<VT>*> m_byNext;
};

class Layer;
Layer* g_layer = nullptr;

// ---- The layer. ---------------------------------------------------------------------------------------------------------

class Layer {
public:
	Layer(const Config& config, const Device& device) : config(config), next(device.vt), nextDevice(device.impl, device.vt) {}

	Config config;
	const DeviceVTable* next = nullptr;
	Device nextDevice;
	DeviceVTable table{};
	detail::LayerTable layerTable{};
	Hooks hooks{};
	ma::GuardObserver observer{};

	WrapSet<CommandListVTable> listTables;
	WrapSet<QueueVTable> queueTables;
	WrapSet<ResourceVTable> resourceTables;
	WrapSet<SwapchainVTable> swapchainTables;

	// Registry.
	std::mutex mutex;
	uint64_t nextId = 1;
	uint64_t generation = 1;
	std::unordered_map<uint64_t, ResourceInfo> resources;
	std::unordered_map<uint64_t, HeapInfo> heaps;
	std::map<uint64_t, Guard> guards;
	std::map<std::pair<uint64_t, uint64_t>, uint64_t> guardByAllocation;
	std::unordered_map<uint32_t, uint64_t> guardByOwner;
	std::unordered_map<uint64_t, ViewInfo> views;
	std::unordered_map<uint64_t, Timeline> timelines;
	DescriptorHeapHandle clientHeap{};
	std::vector<Deferred> deferred;
	// The value of the checker submission being prepared, from when it picks the resources it reads until it is submitted or
	// given up; 0 without one. Nothing it picked may go before then, though `submitted` does not count it yet.
	uint64_t planned = 0;
	std::condition_variable planSettled;
	std::mt19937 random{0x6D656D63u};

	// Command logs, by ListKey. A backend may give all its lists one impl (Vulkan: the device), so the handle names the list.
	std::shared_mutex logMutex;
	std::unordered_map<uint64_t, std::shared_ptr<ListLog>> logs;
	std::atomic<uint64_t> logEpoch{1};

	// Reports.
	std::mutex reportMutex;
	std::unordered_map<std::string, uint64_t> seen;
	std::map<std::string, uint64_t> byKind;
	std::ofstream findingsFile;
	Counters counters;
	std::atomic<bool> stopped{false};
	std::atomic<uint64_t> frame{0};

	// The GPU checker.
	std::mutex checkMutex;
	bool checkerReady = false, checkerFailed = false;
	PipelineLayoutPtr layout;
	PipelinePtr pipeline;
	CommandAllocatorPtr allocator;
	CommandListPtr list;
	TimelinePtr timeline;
	std::atomic<uint64_t> submitted{0};
	Queue graphics;
	GpuBuffer upload, tableBuffer, out, readback, detail;
	std::vector<Tile> tiles;
	std::vector<TileRef> refs;
	bool inFlight = false;
	uint64_t inFlightValue = 0;
	std::vector<TileRef> inFlightRefs;
	uint64_t boundary = 0;

	// The serializer.
	std::mutex laneMutex;
	std::condition_variable laneSignal;
	// By QueueKey. Vulkan gives every queue the device as its impl, so the handle names the queue.
	std::unordered_map<uint64_t, std::unique_ptr<Lane>> lanes;
	bool armed = false;
	// The next check takes every hash as the baseline instead of comparing.
	std::atomic<bool> rebaseline{false};
	// Set when content checks arm: the serializer waits for the device to go idle and takes baselines first.
	std::atomic<bool> baselineFirst{false};
	uint64_t pendingOps = 0;
	uint64_t armUntil = 0;
	std::atomic<uint32_t> armRequest{0};
	uint64_t enqueuedSeq = 0;
	bool quit = false;
	std::thread serializer;

	// The self-test: one pass that declares bytes [0, 4096) of a buffer and also writes bytes [8192, 12288).
	ResourcePtr selfTestBuffer;
	GpuBuffer selfTestUpload;
	CommandAllocatorPtr selfTestAllocator;
	CommandListPtr selfTestList;
	bool selfTestDone = false;
	bool heapWarned = false;

	bool Content() const noexcept { return config.mode == Mode::Content; }

	template <class F>
	void Count(F&& update) {
		std::scoped_lock lock(reportMutex);
		update(counters);
	}

	// ---- Command logs ----

	std::shared_ptr<ListLog> LogOf(const CommandList* list, bool create) {
		if (!list || !list->impl) return {};
		const uint64_t key = ListKey(*list);
		{
			std::shared_lock lock(logMutex);
			if (const auto found = logs.find(key); found != logs.end()) return found->second;
		}
		if (!create) return {};
		std::unique_lock lock(logMutex);
		auto& log = logs[key];
		if (!log) log = std::make_shared<ListLog>();
		return log;
	}

	ListLog* FastLog(const CommandList* list) {
		struct Cache { uint64_t key = 0; std::shared_ptr<ListLog> log; uint64_t epoch = 0; };
		thread_local Cache cache;
		const auto epoch = logEpoch.load(std::memory_order_acquire);
		const uint64_t key = ListKey(*list);
		if (cache.key != key || cache.epoch != epoch || !cache.log) {
			cache.log = LogOf(list, true);
			cache.key = key;
			cache.epoch = epoch;
		}
		return cache.log.get();
	}

	void DropLog(uint64_t key) {
		std::unique_lock lock(logMutex);
		logs.erase(key);
		logEpoch.fetch_add(1, std::memory_order_acq_rel);
	}

	// ---- Registry ----

	std::string NameOf(uint64_t key) {
		if (const auto found = resources.find(key); found != resources.end())
			return found->second.name.empty() ? fmt::format("<unnamed #{}>", found->second.id) : found->second.name;
		return fmt::format("<unknown {:#x}>", key);
	}

	void Register(const Resource& resource, const ResourceDesc& desc, HeapHandle heap, uint64_t offset, bool placed) {
		ResourceInfo info;
		info.handle = resource.GetHandle();
		info.texture = desc.type != ResourceType::Buffer;
		info.heapType = desc.heapType;
		info.lifetime = desc.contentLifetime;
		info.flags = desc.resourceFlags;
		if (desc.type == ResourceType::Buffer) {
			info.bytes = desc.buffer.sizeBytes;
		} else {
			info.format = desc.texture.format;
			info.width = desc.texture.width;
			info.height = desc.texture.height;
			// A volume's depth is not array slices: views and declarations give it one.
			info.layers = desc.type == ResourceType::Texture3D ? 1 : desc.texture.depthOrLayers;
			info.mips = desc.texture.mipLevels;
		}
		info.placed = placed;
		info.heap = placed ? KeyOf(heap) : 0;
		info.heapOffset = offset;
		if (desc.debugName) info.name = desc.debugName;
		std::scoped_lock lock(mutex);
		info.id = nextId++;
		const auto key = KeyOf(info.handle);
		if (placed)
			if (const auto found = heaps.find(info.heap); found != heaps.end()) found->second.placed[offset] = key;
		resources[key] = std::move(info);
		++generation;
	}

	void Unregister(ResourceHandle handle) {
		std::scoped_lock lock(mutex);
		const auto key = KeyOf(handle);
		const auto found = resources.find(key);
		if (found == resources.end()) return;
		if (found->second.placed)
			if (const auto heap = heaps.find(found->second.heap); heap != heaps.end()) {
				const auto at = heap->second.placed.find(found->second.heapOffset);
				if (at != heap->second.placed.end() && at->second == key) heap->second.placed.erase(at);
			}
		resources.erase(found);
		++generation;
	}

	void Placed(HeapHandle heap, uint64_t offset, uint64_t bytes, uint64_t after) {
		std::scoped_lock lock(mutex);
		const auto heapKey = KeyOf(heap);
		Guard guard;
		guard.id = nextId++;
		guard.heap = heapKey;
		guard.allocOffset = offset;
		guard.allocBytes = bytes;
		guard.padOffset = offset + bytes;
		guard.padBytes = std::min<uint64_t>(after, kMaxGuardBytes) & ~uint64_t(3);
		if (const auto found = heaps.find(heapKey); found != heaps.end())
			guard.padBytes = std::min(guard.padBytes, found->second.bytes > guard.padOffset ? found->second.bytes - guard.padOffset : 0);
		if (guard.padBytes == 0) return;
		guard.owner = static_cast<uint32_t>(guard.id & kOwnerMask);
		guard.seed = static_cast<uint32_t>(random());
		guard.expected = PatternHash(guard.owner, guard.seed, guard.side, static_cast<uint32_t>(guard.padBytes / 4));
		guardByAllocation[{heapKey, offset}] = guard.id;
		guardByOwner[guard.owner] = guard.id;
		guards[guard.id] = guard;
		Count([](Counters& c) { ++c.guardsLive; });
		++generation;
	}

	void Freed(HeapHandle heap, uint64_t offset) {
		uint64_t waitFor = 0;
		{
			std::unique_lock lock(mutex);
			const auto found = guardByAllocation.find({KeyOf(heap), offset});
			if (found == guardByAllocation.end()) return;
			if (const auto guard = guards.find(found->second); guard != guards.end()) {
				// A fill still on its way would write the pad after a new allocation took the bytes: wait for it, first for its
				// submission when that is being prepared. Only this call removes the guard, so it outlives the wait.
				planSettled.wait(lock, [&] { return !guard->second.fillPlanned; });
				if (guard->second.fillValue > 0) waitFor = guard->second.fillValue;
				if (const auto owner = guardByOwner.find(guard->second.owner); owner != guardByOwner.end() && owner->second == guard->second.id)
					guardByOwner.erase(owner);
				guards.erase(guard);
				Count([](Counters& c) { c.guardsLive -= c.guardsLive ? 1 : 0; });
			}
			guardByAllocation.erase(found);
			++generation;
		}
		if (waitFor && timeline && timeline->GetCompletedValue() < waitFor) timeline->HostWait(waitFor);
	}

	void RecordView(DescriptorSlot slot, ResourceHandle resource, uint32_t mip, uint32_t mips, uint32_t slice, uint32_t slices, bool readOnly) {
		std::scoped_lock lock(mutex);
		views[(uint64_t(slot.heap.index) << 32) ^ (uint64_t(slot.heap.generation) << 56) ^ slot.index] = {resource, mip, mips, slice, slices, readOnly};
	}

	std::optional<ViewInfo> ViewOf(DescriptorSlot slot) {
		std::scoped_lock lock(mutex);
		const auto found = views.find((uint64_t(slot.heap.index) << 32) ^ (uint64_t(slot.heap.generation) << 56) ^ slot.index);
		if (found == views.end()) return std::nullopt;
		return found->second;
	}

	void SetName(ResourceHandle handle, const char* name) {
		if (!name) return;
		std::scoped_lock lock(mutex);
		if (const auto found = resources.find(KeyOf(handle)); found != resources.end()) found->second.name = name;
	}

	// ---- Deferred destruction: nothing the checker may still read goes before the checker is done with it. ----

	uint64_t CompletedValue() { return timeline ? timeline->GetCompletedValue() : UINT64_MAX; }

	// The caller has taken the object out of the registry, so no later check picks it.
	void Destroy(Deferred item) {
		{
			std::scoped_lock lock(mutex);
			item.after = std::max(submitted.load(), planned);
			if (item.after > CompletedValue()) {
				deferred.push_back(std::move(item));
				return;
			}
		}
		Forward(item);
	}

	// Ends what set `planned`, whether it was submitted or given up. Under `mutex`. A value given up is signaled only by some
	// later submission, if any, so what was destroyed meanwhile waits for the last one made instead.
	void SettlePlanned() {
		planned = 0;
		for (auto& item : deferred) item.after = std::min(item.after, submitted.load());
		planSettled.notify_all();
	}

	void Forward(const Deferred& item) {
		if (item.hold) item.hold->Reset();
		auto context = item.context;
		ResourceHandle resource{};
		resource.index = static_cast<uint32_t>(item.handle >> 32);
		resource.generation = static_cast<uint32_t>(item.handle);
		switch (item.kind) {
		case Deferred::Kind::Buffer: next->destroyBuffer(&context, resource); break;
		case Deferred::Kind::Texture: next->destroyTexture(&context, resource); break;
		case Deferred::Kind::Heap: {
			HeapHandle heap{};
			heap.index = resource.index;
			heap.generation = resource.generation;
			next->destroyHeap(&context, heap);
			break;
		}
		}
	}

	void FlushDeferred(bool all) {
		std::vector<Deferred> ready;
		{
			std::scoped_lock lock(mutex);
			const uint64_t done = all ? UINT64_MAX : CompletedValue();
			auto split = std::stable_partition(deferred.begin(), deferred.end(), [&](const Deferred& item) { return item.after > done; });
			ready.assign(split, deferred.end());
			deferred.erase(split, deferred.end());
		}
		for (const auto& item : ready) Forward(item);
	}

	// ---- Reports ----

	void OpenDump() {
		if (config.dumpDir.empty()) return;
		std::error_code error;
		std::filesystem::create_directories(config.dumpDir, error);
		findingsFile.open(std::filesystem::path(config.dumpDir) / "findings.jsonl", std::ios::out | std::ios::trunc);
		if (!findingsFile) spdlog::warn("[MEMCHECK] cannot write findings.jsonl in {}", config.dumpDir);
	}

	void Report(const Finding& finding) {
		std::string message;
		bool stop = false;
		if (finding.resource == kSelfTestBuffer) {
			// The self-test's own findings show that the checks work; they are not errors of the run.
			std::scoped_lock lock(reportMutex);
			++counters.selfTestFindings;
			spdlog::info("[MEMCHECK] self-test found: {} in '{}': '{}' {}", finding.kind, finding.passes, finding.resource, finding.where);
			if (findingsFile) {
				findingsFile << "{\"kind\":" << Json(finding.kind) << ",\"selfTest\":true,\"error\":false,\"passes\":" << Json(finding.passes)
							 << ",\"resource\":" << Json(finding.resource) << ",\"where\":" << Json(finding.where) << ",\"detail\":"
							 << Json("the self-test's planted write, expected: it shows the check works") << "}\n";
				findingsFile.flush();
			}
			return;
		}
		{
			std::scoped_lock lock(reportMutex);
			++counters.findings;
			++byKind[finding.kind];
			const auto key = finding.kind + "|" + finding.passes + "|" + finding.resource;
			const auto repeats = seen[key]++;
			if (finding.error) ++counters.errors;
			else ++counters.warnings;
			if (repeats) return;
			message = fmt::format("[MEMCHECK] {}: {} in {} '{}' (frame {}, boundary {}, {} queue, list '{}'): '{}' {}{}{}",
				finding.error ? "error" : "warning", finding.kind, finding.passes.find(',') != std::string::npos ? "passes" : "pass",
				finding.passes.empty() ? "<none>" : finding.passes, finding.frame, finding.boundary, finding.queue,
				finding.list, finding.resource, finding.where, finding.detail.empty() ? "" : " - ", finding.detail);
			const uint64_t logged = finding.error ? counters.errors : counters.warnings;
			if (seen.size() <= 64 || logged <= 32) {
				if (finding.error) spdlog::error("{}", message);
				else spdlog::warn("{}", message);
			}
			if (findingsFile) {
				findingsFile << "{\"kind\":" << Json(finding.kind) << ",\"error\":" << (finding.error ? "true" : "false")
							 << ",\"frame\":" << finding.frame << ",\"boundary\":" << finding.boundary << ",\"queue\":" << Json(finding.queue)
							 << ",\"list\":" << Json(finding.list) << ",\"passes\":" << Json(finding.passes)
							 << ",\"resource\":" << Json(finding.resource) << ",\"where\":" << Json(finding.where)
							 << ",\"detail\":" << Json(finding.detail) << "}\n";
				findingsFile.flush();
			}
			stop = finding.error && config.stop != Stop::Collect && !stopped.exchange(true);
		}
		if (stop) {
			WriteSummaryFile();
#if defined(_WIN32)
			if (config.stop == Stop::Break && IsDebuggerPresent()) __debugbreak();
#endif
			if (config.fatal) config.fatal(fmt::format("{} in '{}'", finding.kind, finding.passes).c_str());
		}
	}

	void WriteSummaryFile() {
		if (config.dumpDir.empty()) return;
		std::scoped_lock lock(reportMutex);
		std::ofstream file(std::filesystem::path(config.dumpDir) / "summary.json", std::ios::out | std::ios::trunc);
		if (!file) return;
		file << "{\n  \"errors\": " << counters.errors << ",\n  \"warnings\": " << counters.warnings << ",\n  \"findings\": " << counters.findings
			 << ",\n  \"unique\": " << seen.size() << ",\n  \"boundaries\": " << counters.boundaries << ",\n  \"guardChecks\": " << counters.guardChecks
			 << ",\n  \"guardsLive\": " << counters.guardsLive << ",\n  \"guardsUnchecked\": " << counters.guardsUnchecked
			 << ",\n  \"itemsChecked\": " << counters.itemsChecked << ",\n  \"bytesChecked\": " << counters.bytesChecked
			 << ",\n  \"selfTestFindings\": " << counters.selfTestFindings << ",\n  \"listsChecked\": " << counters.listsChecked << ",\n  \"unannotatedLists\": " << counters.unannotatedLists
			 << ",\n  \"frames\": " << frame.load() << ",\n  \"byKind\": {";
		bool first = true;
		for (const auto& [kind, count] : byKind) {
			file << (first ? "" : ",") << "\n    " << Json(kind) << ": " << count;
			first = false;
		}
		file << "\n  },\n  \"byFinding\": {";
		first = true;
		for (const auto& [key, count] : seen) {
			file << (first ? "" : ",") << "\n    " << Json(key) << ": " << count;
			first = false;
		}
		file << "\n  }\n}\n";
	}

	// ---- Command checks (level 0): writes with exact destinations, against the enclosing pass's declarations. ----

	// A texture's mip and slice counts, for ranges that say "the rest" (UINT32_MAX, as views and declarations of whole resources do).
	struct Extent {
		uint32_t mips = UINT32_MAX, slices = UINT32_MAX;
	};

	Extent ExtentOf(ResourceHandle handle) {
		std::scoped_lock lock(mutex);
		const auto found = resources.find(KeyOf(handle));
		if (found == resources.end() || !found->second.texture) return {};
		return {std::max(found->second.mips, 1u), std::max(found->second.layers, 1u)};
	}

	// The end of [first, first + count), with "the rest" and counts past the resource ending at its last.
	static uint64_t RangeEnd(uint32_t first, uint32_t count, uint32_t total) noexcept {
		const uint64_t end = count == UINT32_MAX ? UINT64_MAX : uint64_t(first) + count;
		return total == UINT32_MAX ? end : std::min<uint64_t>(end, total);
	}

	static bool Covers(const DeclaredUse& use, const Event& event, Extent extent) noexcept {
		if (!use.write || KeyOf(use.resource) != KeyOf(event.resource)) return false;
		if (event.texture) {
			return event.mip >= use.mip && RangeEnd(event.mip, event.mips, extent.mips) <= RangeEnd(use.mip, use.mips, extent.mips)
				&& event.slice >= use.slice && RangeEnd(event.slice, event.slices, extent.slices) <= RangeEnd(use.slice, use.slices, extent.slices);
		}
		const uint64_t end = use.byteSize == UINT64_MAX ? UINT64_MAX : use.byteOffset + use.byteSize;
		const uint64_t eventEnd = event.size == UINT64_MAX ? UINT64_MAX : event.offset + event.size;
		return event.offset >= use.byteOffset && eventEnd <= end;
	}

	// What the uses declare of the resource, for a finding: "; declared: write mips 0-1 slices 0-1" or "; declared: nothing of it".
	std::string DeclaredOf(const std::vector<DeclaredUse>& uses, const Event& event) {
		std::string out;
		for (const auto& use : uses) {
			if (KeyOf(use.resource) != KeyOf(event.resource)) continue;
			out += out.empty() ? "; declared: " : ", ";
			out += use.write ? "write" : "read";
			const auto count = [](uint32_t first, uint32_t n) { return n == UINT32_MAX ? fmt::format("{}-", first) : fmt::format("{}-{}", first, uint64_t(first) + n); };
			if (event.texture) out += fmt::format(" mips {} slices {}", count(use.mip, use.mips), count(use.slice, use.slices));
			else out += use.byteSize == UINT64_MAX ? fmt::format(" bytes {}-", use.byteOffset) : fmt::format(" bytes {}-{}", use.byteOffset, use.byteOffset + use.byteSize);
		}
		return out.empty() ? std::string("; declared: nothing of it") : out;
	}

	std::string PassesOf(const ListLog& log) {
		if (!log.annotation) return {};
		std::string names;
		for (const auto& pass : log.annotation->passes) {
			if (!names.empty()) names += ", ";
			names += pass.name.empty() ? "<unnamed>" : pass.name;
		}
		if (names.empty()) names = log.annotation->label;
		return names;
	}

	template <class Visit>
	void Walk(const ListLog& log, Visit&& visit, int depth = 0) {
		for (const auto& event : log.events) {
			if (event.kind == EventKind::Execute) {
				if (depth > 0 || !event.secondary) continue;
				std::shared_ptr<ListLog> secondary;
				{
					std::shared_lock lock(logMutex);
					if (const auto found = logs.find(event.secondary); found != logs.end()) secondary = found->second;
				}
				if (secondary) Walk(*secondary, visit, depth + 1);
				continue;
			}
			visit(event);
		}
	}

	void Declare(ResourceHandle handle, bool feedback, const char* owner) {
		std::scoped_lock lock(mutex);
		const auto found = resources.find(KeyOf(handle));
		if (found == resources.end()) return;
		if (feedback) found->second.feedback = true;
		if (owner) found->second.owner = owner;
	}

	std::string OwnerOf(ResourceHandle handle) {
		std::scoped_lock lock(mutex);
		const auto found = resources.find(KeyOf(handle));
		return found == resources.end() ? std::string() : found->second.owner;
	}

	bool Registered(ResourceHandle handle) {
		std::scoped_lock lock(mutex);
		return resources.contains(KeyOf(handle));
	}

	// Whether writes to the resource are checked: device-local resources only, as the content checks. A readback heap's buffer
	// is a copy's destination for the host, which no GPU work reads, and its regions are kept apart by the service that owns
	// it (ORG's RunReadback), not by graph declarations.
	bool Checked(ResourceHandle handle) {
		std::scoped_lock lock(mutex);
		const auto found = resources.find(KeyOf(handle));
		return found != resources.end() && found->second.heapType != HeapType::Readback;
	}

	void CheckCommands(const ListLog& log, QueueKind queue, uint64_t boundaryIndex) {
		const auto* annotation = log.annotation.get();
		Count([&](Counters& c) {
			++c.listsChecked;
			c.unannotatedLists += annotation ? 0 : 1;
		});
		int pass = -1;
		bool skipped = false;
		Walk(log, [&](const Event& event) {
			if (event.kind == EventKind::PassBegin) {
				pass = static_cast<int>(event.pass);
				skipped = event.skipped;
				return;
			}
			if (event.kind == EventKind::PassEnd) {
				pass = -1;
				skipped = false;
				return;
			}
			if (event.kind != EventKind::Write || !event.resource.valid() || !Checked(event.resource)) return;
			Finding finding;
			finding.frame = frame.load(std::memory_order_relaxed);
			finding.boundary = boundaryIndex;
			finding.queue = QueueName(queue);
			finding.list = log.name;
			finding.detail = fmt::format("{} ({} list)", event.what, ListKindName(annotation));
			{
				std::scoped_lock lock(mutex);
				finding.resource = NameOf(KeyOf(event.resource));
			}
			finding.where = event.texture ? fmt::format("mip {} slice {}", event.mip, event.slice)
										  : fmt::format("bytes {}-{}", event.offset, event.size == UINT64_MAX ? UINT64_MAX : event.offset + event.size);
			if (!annotation) {
				finding.kind = "unannotated-write";
				finding.error = config.strictForeign;
				finding.passes = log.name.empty() ? "<unannotated list>" : log.name;
				Report(finding);
				return;
			}
			if (annotation->kind == ListKind::Passes) {
				if (pass < 0 || pass >= static_cast<int>(annotation->passes.size())) {
					finding.kind = "command-undeclared";
					finding.passes = PassesOf(log);
					finding.detail += ", outside any pass";
					Report(finding);
					return;
				}
				const auto& declared = annotation->passes[pass];
				finding.passes = declared.name;
				if (skipped) {
					finding.kind = "command-undeclared";
					finding.detail += ", in a skipped pass";
					Report(finding);
					return;
				}
				const auto extent = ExtentOf(event.resource);
				if (std::ranges::any_of(declared.uses, [&](const DeclaredUse& use) { return Covers(use, event, extent); })) return;
				const auto owner = OwnerOf(event.resource);
				if (!owner.empty() && owner == declared.name) return;
				finding.detail += owner.empty() ? DeclaredOf(declared.uses, event) : fmt::format("; the resource is '{}''s own", owner);
				finding.kind = declared.thirdParty ? "third-party-write" : "command-undeclared";
				Report(finding);
				return;
			}
			if (annotation->kind == ListKind::EntryBarriers) {
				finding.kind = "command-undeclared";
				finding.passes = annotation->label;
				Report(finding);
				return;
			}
			// Lists with no pass: their accesses, when they declare any.
			const auto extent = ExtentOf(event.resource);
			if (annotation->accesses.empty() || std::ranges::any_of(annotation->accesses, [&](const DeclaredUse& use) { return Covers(use, event, extent); }))
				return;
			finding.detail += DeclaredOf(annotation->accesses, event);
			finding.kind = "command-undeclared";
			finding.passes = annotation->label;
			Report(finding);
		});
	}

	// ---- The GPU checker ----

	bool EnsureBuffer(GpuBuffer& buffer, uint64_t bytes, HeapType heap, ResourceFlags flags, const char* name, bool viewRef) {
		if (buffer.resource && buffer.bytes >= bytes) return true;
		uint64_t size = 64 * 1024;
		while (size < bytes) size *= 2;
		buffer = {};
		const auto desc = helpers::ResourceDesc::Buffer(ContentLifetime::Persistent, size, heap, flags, name);
		if (nextDevice.CreateCommittedResource(desc, buffer.resource) != Result::Ok || !buffer.resource) {
			buffer = {};
			return false;
		}
		buffer.bytes = size;
		if (heap != HeapType::DeviceLocal) buffer.resource->Map(&buffer.mapped, 0, size);
		if (viewRef) {
			buffer.viewSlot = nextDevice.GetBufferViewRef({buffer.resource->GetHandle(), 0}).viewSlot;
			if (!buffer.viewSlot) {
				buffer = {};
				return false;
			}
		}
		return true;
	}

	bool EnsureChecker() {
		if (checkerReady) return true;
		if (checkerFailed) return false;
		if (!clientHeap.valid()) return false;
		const auto fail = [&](const char* what) {
			checkerFailed = true;
			spdlog::error("[MEMCHECK] the GPU checker is off: {}. Guards and content are not checked.", what);
			return false;
		};
		graphics = next->getQueue(&nextDevice, QueueKind::Graphics);
		if (!graphics) return fail("no graphics queue");
		if (nextDevice.CreateTimeline(timeline, 0, "memcheck") != Result::Ok || !timeline) return fail("no timeline");
		{
			std::scoped_lock lock(mutex);
			timelines[KeyOf(timeline->GetHandle())] = timeline.Get();
		}
		if (nextDevice.CreateCommandAllocator(QueueKind::Graphics, allocator) != Result::Ok || !allocator) return fail("no command allocator");
		if (nextDevice.CreateCommandList(QueueKind::Graphics, allocator.Get(), list) != Result::Ok || !list) return fail("no command list");
		list->End();
		PushConstantRangeDesc constants{};
		constants.visibility = ShaderStage::Compute;
		constants.num32BitValues = 6;
		if (nextDevice.CreatePipelineLayout(PipelineLayoutDesc{.pushConstants = {&constants, 1}, .flags = PipelineLayoutFlags::PF_None}, layout) != Result::Ok)
			return fail("no pipeline layout");
		SubobjLayout layoutItem{layout->GetHandle()};
		SubobjShader shader{ShaderStage::Compute, {kMemcheckHashSpirv, static_cast<uint32_t>(sizeof(kMemcheckHashSpirv))}, "main"};
		const PipelineStreamItem items[] = {Make(layoutItem), Make(shader)};
		if (nextDevice.CreatePipeline(items, 2, pipeline) != Result::Ok || !pipeline) return fail("the hash kernel did not build");
		checkerReady = true;
		spdlog::info("[MEMCHECK] GPU checker ready");
		return true;
	}

	// The guard buffer of a heap: a buffer over the whole heap, through which the pads are filled and read. Under `mutex`.
	bool GuardBufferOf(HeapInfo& heap) {
		if (heap.viewSlot) return true;
		if (heap.guardTried) return false;
		heap.guardTried = true;
		// Pads in host-visible memory are written by the CPU too; a GPU fill could land on data the CPU just wrote there.
		if (heap.type != HeapType::DeviceLocal || heap.bytes == 0 || heap.bytes > UINT32_MAX) return false;
		const auto desc = helpers::ResourceDesc::Buffer(ContentLifetime::Persistent, heap.bytes, heap.type, RF_None, "memcheck guard view");
		if (nextDevice.CreatePlacedResource(heap.handle, 0, desc, heap.guardBuffer) != Result::Ok || !heap.guardBuffer) {
			heap.guardBuffer.Reset();
			return false;
		}
		heap.viewSlot = nextDevice.GetBufferViewRef({heap.guardBuffer->GetHandle(), 0}).viewSlot;
		if (!heap.viewSlot) heap.guardBuffer.Reset();
		return heap.viewSlot != 0;
	}

	struct Fill {
		uint64_t guard = 0;
		ResourceHandle buffer{};
		uint64_t offset = 0, bytes = 0, uploadOffset = 0;
		uint32_t owner = 0, seed = 0, side = 0;
	};

	// Builds the tile table (guards, and with `content` the device-local buffers) and the fills. Under `mutex`.
	void Plan(bool content, std::vector<Fill>& fills) {
		tiles.clear();
		refs.clear();
		uint64_t unchecked = 0;
		for (auto& [id, guard] : guards) {
			auto heap = heaps.find(guard.heap);
			if (heap == heaps.end() || !GuardBufferOf(heap->second)) {
				++unchecked;
				continue;
			}
			if (!guard.filled) {
				fills.push_back({guard.id, heap->second.guardBuffer->GetHandle(), guard.padOffset, guard.padBytes, 0, guard.owner, guard.seed, guard.side});
				guard.fillPlanned = true;
				continue;
			}
			tiles.push_back({heap->second.viewSlot, static_cast<uint32_t>(guard.padOffset), static_cast<uint32_t>(guard.padBytes / 4), 0});
			refs.push_back({true, guard.id, guard.generation, 0});
		}
		Count([&](Counters& c) { c.guardsUnchecked = unchecked; });
		if (!content) return;
		uint64_t items = 0, bytes = 0;
		for (auto& [key, info] : resources) {
			if (info.texture || info.heapType != HeapType::DeviceLocal || info.bytes < 4 || info.bytes > UINT32_MAX) continue;
			if (!config.resources.empty() && !AnyGlob(config.resources, info.name)) continue;
			if (!config.exclude.empty() && AnyGlob(config.exclude, info.name)) continue;
			if (!info.refTried) {
				info.refTried = true;
				info.viewSlot = nextDevice.GetBufferViewRef({info.handle, 0}).viewSlot;
			}
			if (!info.viewSlot) continue;
			const uint32_t count = static_cast<uint32_t>((info.bytes + kTileBytes - 1) / kTileBytes);
			if (info.hashes.size() != count) {
				info.hashes.assign(count, 0);
				info.hashValid.assign(count, 0);
			}
			for (uint32_t tile = 0; tile < count; ++tile) {
				const uint64_t start = tile * kTileBytes;
				const uint64_t length = std::min(kTileBytes, info.bytes - start) & ~uint64_t(3);
				if (!length) continue;
				tiles.push_back({info.viewSlot, static_cast<uint32_t>(start), static_cast<uint32_t>(length / 4), 0});
				refs.push_back({false, key, 0, tile});
			}
			++items;
			bytes += info.bytes;
		}
		Count([&](Counters& c) {
			c.itemsChecked = items;
			c.bytesChecked = bytes;
		});
	}

	// Records and submits one check: fills, then the hash of every tile. Returns false when nothing was submitted.
	bool SubmitCheck(bool content) {
		if (!EnsureChecker()) return false;
		std::vector<Fill> fills;
		const uint64_t value = submitted.load() + 1;
		bool made = false;
		// Every way out of here ends the plan: frees and destructions wait for it.
		const auto settle = [&] {
			std::scoped_lock lock(mutex);
			for (const auto& fill : fills)
				if (auto guard = guards.find(fill.guard); guard != guards.end()) {
					guard->second.fillPlanned = false;
					if (!made) continue;
					guard->second.filled = true;
					guard->second.fillValue = value;
				}
			SettlePlanned();
		};
		struct AtExit {
			const decltype(settle)& run;
			~AtExit() { run(); }
		};
		const AtExit atExit{settle};
		{
			std::scoped_lock lock(mutex);
			planned = value;
			Plan(content, fills);
		}
		if (tiles.empty() && fills.empty()) return false;
		uint64_t uploadBytes = tiles.size() * sizeof(Tile);
		for (auto& fill : fills) {
			fill.uploadOffset = (uploadBytes + 255) & ~uint64_t(255);
			uploadBytes = fill.uploadOffset + fill.bytes;
		}
		const uint64_t outBytes = std::max<uint64_t>(tiles.size() * 8, 256);
		if (!EnsureBuffer(upload, std::max<uint64_t>(uploadBytes, 256), HeapType::Upload, RF_None, "memcheck upload", false)
			|| !EnsureBuffer(tableBuffer, std::max<uint64_t>(tiles.size() * sizeof(Tile), 256), HeapType::DeviceLocal, RF_None, "memcheck tiles", true)
			|| !EnsureBuffer(out, outBytes, HeapType::DeviceLocal, RF_AllowUnorderedAccess, "memcheck hashes", true)
			|| !EnsureBuffer(readback, outBytes, HeapType::Readback, RF_None, "memcheck readback", false) || !upload.mapped || !readback.mapped) {
			if (!checkerFailed) spdlog::error("[MEMCHECK] the checker's buffers could not be made");
			checkerFailed = true;
			return false;
		}
		auto* bytes = static_cast<uint8_t*>(upload.mapped);
		if (!tiles.empty()) std::memcpy(bytes, tiles.data(), tiles.size() * sizeof(Tile));
		for (const auto& fill : fills) {
			auto* words = reinterpret_cast<uint32_t*>(bytes + fill.uploadOffset);
			for (uint32_t word = 0; word < fill.bytes / 4; ++word) words[word] = PatternWord(fill.owner, fill.seed, fill.side, word);
		}
		allocator->Recycle();
		auto& commands = list.Get();
		commands.Recycle(allocator.Get());
		commands.SetDescriptorHeaps(clientHeap, std::nullopt);
		auto full = FullMemoryBarrier();
		BarrierBatch barrier{};
		barrier.globals = {&full, 1u};
		commands.Barriers(barrier);
		if (!tiles.empty()) commands.CopyBufferRegion(tableBuffer.resource->GetHandle(), 0, upload.resource->GetHandle(), 0, tiles.size() * sizeof(Tile));
		for (const auto& fill : fills) commands.CopyBufferRegion(fill.buffer, fill.offset, upload.resource->GetHandle(), fill.uploadOffset, fill.bytes);
		commands.Barriers(barrier);
		uint32_t perRow = 0;
		if (!tiles.empty()) {
			perRow = static_cast<uint32_t>(std::min<size_t>(tiles.size(), 65535));
			const uint32_t rows = static_cast<uint32_t>((tiles.size() + perRow - 1) / perRow);
			const uint32_t constants[6] = {tableBuffer.viewSlot, 0, out.viewSlot, 0, static_cast<uint32_t>(tiles.size()), perRow};
			commands.BindLayout(layout->GetHandle());
			commands.BindPipeline(pipeline->GetHandle());
			commands.PushConstants(ShaderStage::Compute, 0, 0, 0, 6, constants);
			commands.Dispatch(perRow, rows, 1);
			commands.Barriers(barrier);
			commands.CopyBufferRegion(readback.resource->GetHandle(), 0, out.resource->GetHandle(), 0, tiles.size() * 8);
			commands.Barriers(barrier);
		}
		commands.End();
		const TimelinePoint signal{timeline->GetHandle(), value};
		SubmitDesc submit{};
		submit.signals = {&signal, 1u};
		CommandList submittedList = commands;
		if (graphics.vt->submit(&graphics, {&submittedList, 1u}, submit) != Result::Ok) {
			spdlog::error("[MEMCHECK] a check submission failed");
			checkerFailed = true;
			return false;
		}
		submitted.store(value);
		made = true;
		inFlight = true;
		inFlightValue = value;
		inFlightRefs = refs;
		++boundary;
		Count([](Counters& c) { ++c.guardChecks; });
		return true;
	}

	// The pad's bytes, read back now, and what they hold.
	std::string GuardDetail(const Guard& guard, ResourceHandle buffer) {
		if (!EnsureBuffer(detail, guard.padBytes, HeapType::Readback, RF_None, "memcheck detail", false) || !detail.mapped) return "no detail";
		allocator->Recycle();
		auto& commands = list.Get();
		commands.Recycle(allocator.Get());
		auto full = FullMemoryBarrier();
		BarrierBatch barrier{};
		barrier.globals = {&full, 1u};
		commands.Barriers(barrier);
		commands.CopyBufferRegion(detail.resource->GetHandle(), 0, buffer, guard.padOffset, guard.padBytes);
		commands.Barriers(barrier);
		commands.End();
		const uint64_t value = submitted.load() + 1;
		const TimelinePoint signal{timeline->GetHandle(), value};
		SubmitDesc submit{};
		submit.signals = {&signal, 1u};
		CommandList submittedList = commands;
		if (graphics.vt->submit(&graphics, {&submittedList, 1u}, submit) != Result::Ok) return "no detail";
		submitted.store(value);
		timeline->HostWait(value);
		const auto* words = static_cast<const uint32_t*>(detail.mapped);
		const uint32_t count = static_cast<uint32_t>(guard.padBytes / 4);
		int64_t first = -1, last = -1;
		uint32_t bad = 0, zeros = 0, poison = 0;
		std::unordered_map<uint32_t, uint32_t> owners;
		for (uint32_t word = 0; word < count; ++word) {
			const uint32_t expected = PatternWord(guard.owner, guard.seed, guard.side, word);
			if (words[word] == expected) continue;
			if (first < 0) first = word;
			last = word;
			++bad;
			if (words[word] == 0) ++zeros;
			else if (words[word] == kQuietNaN) ++poison;
			if (word % 16 == 0 && (words[word] & ~kOwnerMask) == kQuietNaN) ++owners[words[word] & kOwnerMask];
		}
		if (first < 0) return "the pad reads back intact (written and restored, or a hash mismatch)";
		std::string holds = zeros == bad ? "zeros" : poison == bad ? "relocation poison" : "other data";
		for (const auto& [owner, hits] : owners) {
			if (owner == guard.owner) continue;
			std::scoped_lock lock(mutex);
			if (const auto other = guardByOwner.find(owner); other != guardByOwner.end())
				if (const auto otherGuard = guards.find(other->second); otherGuard != guards.end()) {
					const auto heap = heaps.find(otherGuard->second.heap);
					uint64_t ownerKey = 0;
					if (heap != heaps.end())
						if (const auto at = heap->second.placed.find(otherGuard->second.allocOffset); at != heap->second.placed.end()) ownerKey = at->second;
					holds = fmt::format("the pad of '{}'", ownerKey ? NameOf(ownerKey) : std::string("<unplaced allocation>"));
				}
			break;
		}
		return fmt::format("pad bytes {}-{} of {} damaged ({} words), first bad value {:#010x}, holds {}", first * 4, last * 4 + 4,
			guard.padBytes, bad, words[first], holds);
	}

	struct Legal {
		std::unordered_map<uint64_t, std::vector<std::pair<uint64_t, uint64_t>>> writes;
		std::unordered_set<uint64_t> starts;
		bool thirdParty = false;
		// A list with no passes that declares no accesses (an upload, an external client's untracked work) may write anything,
		// as the command checks allow.
		bool unrestricted = false;
	};

	Legal LegalOf(const ListLog& log) {
		Legal legal;
		const auto* annotation = log.annotation.get();
		legal.unrestricted = annotation && annotation->kind != ListKind::Passes && annotation->kind != ListKind::EntryBarriers &&
		                     annotation->accesses.empty();
		std::vector<uint8_t> ran;
		if (annotation) {
			ran.assign(annotation->passes.size(), 0);
			bool markers = false;
			Walk(log, [&](const Event& event) {
				if (event.kind == EventKind::PassBegin && event.pass < ran.size()) {
					markers = true;
					ran[event.pass] = event.skipped ? 0 : 1;
				}
			});
			if (!markers) std::fill(ran.begin(), ran.end(), 1);
			for (size_t pass = 0; pass < annotation->passes.size(); ++pass) {
				if (!ran[pass]) continue;
				legal.thirdParty = legal.thirdParty || annotation->passes[pass].thirdParty;
				for (const auto& use : annotation->passes[pass].uses) {
					if (use.startsContents) legal.starts.insert(KeyOf(use.resource));
					if (use.write)
						legal.writes[KeyOf(use.resource)].emplace_back(use.byteOffset,
							use.byteSize == UINT64_MAX ? UINT64_MAX : use.byteOffset + use.byteSize);
				}
			}
			for (const auto& use : annotation->accesses)
				if (use.write)
					legal.writes[KeyOf(use.resource)].emplace_back(use.byteOffset, use.byteSize == UINT64_MAX ? UINT64_MAX : use.byteOffset + use.byteSize);
		}
		Walk(log, [&](const Event& event) {
			if (event.kind == EventKind::Start) legal.starts.insert(KeyOf(event.resource));
			if (event.kind == EventKind::Resolve)
				legal.writes[KeyOf(event.resource)].emplace_back(event.offset, event.size == UINT64_MAX ? UINT64_MAX : event.offset + event.size);
		});
		return legal;
	}

	// Waits for the in-flight check and turns its hashes into findings. `boundaryLists` are the lists it followed (empty: a
	// once-per-frame guard check).
	void Complete(const Boundary* after) {
		if (!inFlight) return;
		timeline->HostWait(inFlightValue);
		inFlight = false;
		Count([](Counters& c) { ++c.boundaries; });
		const auto* hashes = static_cast<const uint32_t*>(readback.mapped);
		std::vector<uint64_t> damaged;
		// Changed tiles per content item.
		std::unordered_map<uint64_t, std::vector<uint32_t>> changed;
		{
			std::scoped_lock lock(mutex);
			for (size_t index = 0; index < inFlightRefs.size(); ++index) {
				const auto& ref = inFlightRefs[index];
				const uint64_t hash = (uint64_t(hashes[index * 2 + 1]) << 32) | hashes[index * 2];
				if (ref.guard) {
					const auto guard = guards.find(ref.key);
					if (guard == guards.end() || guard->second.generation != ref.generation) continue;
					if (hash != guard->second.expected) damaged.push_back(ref.key);
					continue;
				}
				const auto item = resources.find(ref.key);
				if (item == resources.end() || ref.tile >= item->second.hashes.size()) continue;
				auto& info = item->second;
				if (!info.hashValid[ref.tile] || rebaseline) {
					info.hashes[ref.tile] = hash;
					info.hashValid[ref.tile] = 1;
					continue;
				}
				if (info.hashes[ref.tile] == hash) continue;
				info.hashes[ref.tile] = hash;
				if (after) changed[ref.key].push_back(ref.tile);
			}
		}
		rebaseline = false;
		const uint64_t frameNow = frame.load(std::memory_order_relaxed);
		const std::string queue = after ? QueueName(after->queue) : "graphics";
		std::string listNames, passNames;
		if (after)
			for (const auto& log : after->lists) {
				if (!listNames.empty()) listNames += "; ";
				listNames += log->name.empty() ? std::string(ListKindName(log->annotation.get())) : log->name;
				const auto names = PassesOf(*log);
				if (!names.empty()) passNames += (passNames.empty() ? "" : ", ") + names;
			}
		for (const auto id : damaged) {
			Guard guard;
			ResourceHandle buffer{};
			uint64_t ownerKey = 0, nextKey = 0;
			{
				std::scoped_lock lock(mutex);
				const auto found = guards.find(id);
				if (found == guards.end()) continue;
				guard = found->second;
				const auto heap = heaps.find(guard.heap);
				if (heap == heaps.end() || !heap->second.guardBuffer) continue;
				buffer = heap->second.guardBuffer->GetHandle();
				planned = submitted.load() + 1;  // GuardDetail reads the buffer in the next submission
				if (const auto at = heap->second.placed.find(guard.allocOffset); at != heap->second.placed.end()) ownerKey = at->second;
				if (const auto above = heap->second.placed.lower_bound(guard.padOffset + guard.padBytes); above != heap->second.placed.end())
					nextKey = above->second;
			}
			Finding finding;
			finding.kind = "guard";
			finding.frame = frameNow;
			finding.boundary = boundary;
			finding.queue = queue;
			finding.list = after ? listNames : std::string("<since the previous frame>");
			finding.passes = after ? passNames : std::string("<frame>");
			finding.where = fmt::format("after-pad at heap offset {} ({} bytes)", guard.padOffset, guard.padBytes);
			finding.detail = GuardDetail(guard, buffer);
			{
				std::scoped_lock lock(mutex);
				SettlePlanned();
				finding.resource = ownerKey ? NameOf(ownerKey) : std::string("<allocation without a placed resource>");
				finding.detail += fmt::format("; suspects: '{}' (overrun from below), '{}' (underrun from above)", finding.resource,
					nextKey ? NameOf(nextKey) : std::string("<none>"));
			}
			Report(finding);
			// Fill it again so that the next damage shows.
			std::scoped_lock lock(mutex);
			if (const auto found = guards.find(id); found != guards.end()) {
				found->second.filled = false;
				++found->second.generation;
				++generation;
			}
		}
		if (!after || changed.empty()) return;
		for (const auto& log : after->lists) CheckContent(*log, *after, changed, listNames);
	}

	void CheckContent(const ListLog& log, const Boundary& after, std::unordered_map<uint64_t, std::vector<uint32_t>>& changed,
		const std::string& listNames) {
		const auto legal = LegalOf(log);
		if (legal.unrestricted) return;
		const auto* annotation = log.annotation.get();
		const std::string passes = PassesOf(log);
		std::vector<std::pair<uint64_t, std::string>> reports;
		std::scoped_lock lock(mutex);
		const auto overlapsWritten = [&](const ResourceInfo& info) {
			if (!info.placed) return false;
			for (const auto& [key, ranges] : legal.writes) {
				const auto other = resources.find(key);
				if (other == resources.end() || key == KeyOf(info.handle) || !other->second.placed || other->second.heap != info.heap) continue;
				const uint64_t otherEnd = other->second.heapOffset + std::max<uint64_t>(other->second.bytes, 1);
				if (other->second.heapOffset < info.heapOffset + info.bytes && info.heapOffset < otherEnd) return true;
			}
			return false;
		};
		for (auto& [key, tilesChanged] : changed) {
			const auto found = resources.find(key);
			if (found == resources.end()) continue;
			auto& info = found->second;
			// Any pass's shaders may write a feedback buffer.
			if (info.feedback && annotation && annotation->kind == ListKind::Passes) continue;
			const bool written = legal.writes.contains(key);
			if (legal.starts.contains(key)) {
				info.dead = false;
				info.lastLegalWriter = passes;
				info.lastLegalFrame = frame.load();
				continue;
			}
			if (info.dead && !written) continue;
			std::vector<uint32_t> illegal;
			const auto ranges = legal.writes.find(key);
			for (const auto tile : tilesChanged) {
				const uint64_t start = uint64_t(tile) * kTileBytes, end = start + kTileBytes;
				const bool declared = ranges != legal.writes.end() && std::ranges::any_of(ranges->second, [&](const auto& range) {
					return range.first < end && start < range.second;
				});
				if (!declared) illegal.push_back(tile);
			}
			if (written) {
				info.dead = false;
				info.lastLegalWriter = passes;
				info.lastLegalFrame = frame.load();
			}
			const bool sealed = info.lifetime == ContentLifetime::Static && annotation && annotation->kind == ListKind::Passes;
			if (illegal.empty() && !sealed) continue;
			if (!illegal.empty() && !written && overlapsWritten(info)) {
				// Another resource legally wrote these bytes: this one's contents are gone until its next first use.
				info.dead = true;
				continue;
			}
			if (sealed && illegal.empty()) illegal = tilesChanged;
			std::string where;
			for (size_t i = 0; i < illegal.size();) {
				size_t j = i;
				while (j + 1 < illegal.size() && illegal[j + 1] == illegal[j] + 1) ++j;
				if (!where.empty()) where += ", ";
				where += fmt::format("bytes {}-{}", uint64_t(illegal[i]) * kTileBytes, std::min<uint64_t>((uint64_t(illegal[j]) + 1) * kTileBytes, info.bytes));
				i = j + 1;
			}
			reports.emplace_back(key, fmt::format("{}{} ({} tiles){}", sealed ? "sealed resource changed: " : "", where, illegal.size(),
				info.lastLegalWriter.empty() ? std::string() : fmt::format("; last legal writer '{}' in frame {}", info.lastLegalWriter, info.lastLegalFrame)));
		}
		for (auto& [key, where] : reports) {
			Finding finding;
			const auto& info = resources[key];
			finding.kind = !annotation ? "unannotated-write"
				: info.lifetime == ContentLifetime::Static && annotation->kind == ListKind::Passes ? "static-write"
				: legal.thirdParty ? "third-party-write" : "undeclared-write";
			finding.error = annotation || config.strictForeign;
			finding.frame = frame.load();
			finding.boundary = boundary;
			finding.queue = QueueName(after.queue);
			finding.list = listNames;
			finding.passes = passes.empty() ? (log.name.empty() ? std::string("<unannotated list>") : log.name) : passes;
			finding.resource = NameOf(key);
			finding.where = where;
			finding.detail = fmt::format("{} list; declared writes: ", ListKindName(annotation));
			if (const auto ranges = legal.writes.find(key); ranges != legal.writes.end()) {
				for (const auto& range : ranges->second)
					finding.detail += fmt::format("[{}, {}) ", range.first, range.second == UINT64_MAX ? info.bytes : range.second);
			} else {
				finding.detail += "none of this resource";
			}
			mutex.unlock();
			Report(finding);
			mutex.lock();
		}
	}

	// ---- The serializer ----

	Lane* LaneOf(uint64_t key) {
		std::scoped_lock lock(laneMutex);
		const auto found = lanes.find(key);
		return found == lanes.end() ? nullptr : found->second.get();
	}

	// `backend` is the backend's own queue (its table unwrapped).
	Lane* AddLane(const Queue& backend) {
		std::scoped_lock lock(laneMutex);
		auto& lane = lanes[QueueKey(backend)];
		if (!lane) {
			lane = std::make_unique<Lane>();
			lane->key = QueueKey(backend);
			lane->backend = backend;
			lane->kind = backend.GetKind();
			if (Content()) {
				nextDevice.CreateTimeline(lane->timeline, 0, "memcheck lane");
				if (lane->timeline) {
					std::scoped_lock registry(mutex);
					timelines[KeyOf(lane->timeline->GetHandle())] = lane->timeline.Get();
				}
			}
		}
		return lane.get();
	}

	bool Reached(const TimelinePoint& point) {
		Timeline timelineObject;
		{
			std::scoped_lock lock(mutex);
			const auto found = timelines.find(KeyOf(point.t));
			if (found == timelines.end()) return true;  // not one the layer knows (a swapchain acquire): the GPU waits for it
			timelineObject = found->second;
		}
		return timelineObject.GetCompletedValue() >= point.value;
	}

	std::shared_ptr<ListLog> SnapshotLog(const CommandList& commandList) {
		auto log = LogOf(&commandList, false);
		return log ? log : std::make_shared<ListLog>();
	}

	// Under laneMutex. The lane value the operation signals is taken here, so values rise in queue order.
	void EnqueueLocked(Lane& lane, Op op) {
		op.seq = ++enqueuedSeq;
		op.laneValue = ++lane.enqueued;
		op.queued = Clock::now();
		lane.ops.push_back(std::move(op));
		++pendingOps;
		laneSignal.notify_all();
	}

	// Whether a submission on `lane` goes to the serializer. Under laneMutex. Once a lane has waiting operations, later
	// ones wait behind them even after content checks disarm, so the lane's timeline values are signaled in order.
	bool SerialLocked(const Lane& lane) const noexcept { return armed || !lane.ops.empty(); }

	// One backend submission of the serializer, followed by a CPU wait for it.
	bool RunBackend(Lane& lane, std::span<const CommandList> lists, std::span<const TimelinePoint> waits, std::span<const TimelinePoint> signals) {
		const uint64_t value = submitted.load() + 1;
		std::vector<TimelinePoint> allSignals(signals.begin(), signals.end());
		allSignals.push_back({timeline->GetHandle(), value});
		SubmitDesc submit{};
		submit.waits = {waits.data(), static_cast<uint32_t>(waits.size())};
		submit.signals = {allSignals.data(), static_cast<uint32_t>(allSignals.size())};
		Result result;
		{
			std::scoped_lock submitLock(lane.submitMutex);
			result = lane.backend.vt->submit(&lane.backend, {lists.data(), static_cast<uint32_t>(lists.size())}, submit);
		}
		if (result != Result::Ok) {
			// The lists' work is lost: signal what the submission would have, so nothing waits for it forever, and stop.
			spdlog::critical("[MEMCHECK] serialized submission of {} lists failed on the {} queue (result {}); its signals are sent without its work",
				lists.size(), QueueName(lane.kind), static_cast<int>(result));
			{
				std::scoped_lock submitLock(lane.submitMutex);
				lane.backend.vt->submit(&lane.backend, {}, submit);
			}
			submitted.store(value);
			timeline->HostWait(value, 5000);
			if (config.fatal && !stopped.exchange(true)) {
				WriteSummaryFile();
				config.fatal(fmt::format("the layer's serialized submission failed on the {} queue (result {})", QueueName(lane.kind),
					static_cast<int>(result)).c_str());
			}
			return false;
		}
		submitted.store(value);
		timeline->HostWait(value);
		return true;
	}

	void Execute(Lane& lane, Op& op) {
		std::vector<TimelinePoint> signals = op.signals;
		if (lane.timeline) signals.push_back({lane.timeline->GetHandle(), op.laneValue});
		bool ready = false;
		{
			std::scoped_lock check(checkMutex);
			ready = EnsureChecker();
		}
		if (!ready) {
			// No checker (the client heap is not known yet, or the kernel failed): the operation runs as it is.
			if (op.kind == Op::Kind::Submit)
				for (const auto& commandList : op.lists) CheckCommands(*SnapshotLog(commandList), lane.kind, boundary);
			if (timeline) {
				RunBackend(lane, op.kind == Op::Kind::Submit ? std::span<const CommandList>(op.lists) : std::span<const CommandList>{}, op.waits, signals);
			} else {
				SubmitDesc submit{};
				submit.waits = {op.waits.data(), static_cast<uint32_t>(op.waits.size())};
				submit.signals = {signals.data(), static_cast<uint32_t>(signals.size())};
				std::scoped_lock submitLock(lane.submitMutex);
				lane.backend.vt->submit(&lane.backend, {op.lists.data(), static_cast<uint32_t>(op.lists.size())}, submit);
			}
			return;
		}
		if (op.kind == Op::Kind::Submit && !op.lists.empty()) {
			bool waited = false;
			for (const auto& commandList : op.lists) {
				std::span<const TimelinePoint> waits;
				if (!waited) waits = op.waits;
				waited = true;
				if (!RunBackend(lane, {&commandList, 1}, waits, {})) break;
				Boundary after;
				after.queue = lane.kind;
				after.lists.push_back(SnapshotLog(commandList));
				CheckCommands(*after.lists.back(), lane.kind, boundary + 1);
				std::scoped_lock check(checkMutex);
				if (SubmitCheck(true)) Complete(&after);
			}
			RunBackend(lane, {}, {}, signals);
			return;
		}
		RunBackend(lane, {}, op.waits, signals);
	}

	// Takes the first hashes of everything checked, with nothing else running on the device.
	void TakeBaselines() {
		next->deviceWaitIdle(&nextDevice);
		std::scoped_lock check(checkMutex);
		if (!EnsureChecker()) return;
		rebaseline = true;
		if (SubmitCheck(true)) Complete(nullptr);
		rebaseline = false;
	}

	void SerializerLoop() {
		auto stallSince = Clock::now();
		bool stallLogged = false;
		struct Head {
			Lane* lane;
			uint64_t seq;
			std::vector<TimelinePoint> waits;
		};
		std::vector<Head> heads;
		while (true) {
			heads.clear();
			{
				std::unique_lock lock(laneMutex);
				if (quit) return;
				for (auto& [key, lane] : lanes)
					if (!lane->ops.empty()) heads.push_back({lane.get(), lane->ops.front().seq, lane->ops.front().waits});
				if (heads.empty()) {
					stallSince = Clock::now();
					stallLogged = false;
					laneSignal.wait_for(lock, std::chrono::milliseconds(50));
					continue;
				}
			}
			// The oldest operation whose waits are reached. Only this thread takes operations off a lane, so a head seen
			// here is still the head below.
			std::ranges::sort(heads, {}, &Head::seq);
			Lane* pick = nullptr;
			for (const auto& head : heads)
				if (std::ranges::all_of(head.waits, [&](const TimelinePoint& wait) { return Reached(wait); })) {
					pick = head.lane;
					break;
				}
			if (!pick) {
				if (!stallLogged && Clock::now() - stallSince > std::chrono::seconds(config.stallSeconds)) {
					stallLogged = true;
					for (const auto& head : heads)
						for (const auto& wait : head.waits)
							spdlog::warn("[MEMCHECK] serializer stalled: the {} queue's next operation waits for timeline {:#x} value {}",
								QueueName(head.lane->kind), KeyOf(wait.t), wait.value);
				}
				std::this_thread::sleep_for(std::chrono::microseconds(200));
				continue;
			}
			Op op;
			{
				std::scoped_lock lock(laneMutex);
				op = std::move(pick->ops.front());
				pick->ops.pop_front();
			}
			stallSince = Clock::now();
			stallLogged = false;
			if (baselineFirst.exchange(false)) TakeBaselines();
			Execute(*pick, op);
			FlushDeferred(false);
			{
				std::scoped_lock lock(laneMutex);
				--pendingOps;
			}
			laneSignal.notify_all();
		}
	}

	void Drain() {
		std::unique_lock lock(laneMutex);
		laneSignal.wait(lock, [&] { return pendingOps == 0 || quit; });
	}

	// The device as the client sees it: what is made through it is registered and logged like the client's own.
	Device LayeredDevice() { return Device(nextDevice.impl, &table); }

	void RunSelfTest() {
		selfTestDone = true;
		auto device = LayeredDevice();
		constexpr uint64_t bytes = 16 * 1024;
		const auto desc = helpers::ResourceDesc::Buffer(ContentLifetime::Persistent, bytes, HeapType::DeviceLocal, RF_None, kSelfTestBuffer);
		if (device.CreateCommittedResource(desc, selfTestBuffer) != Result::Ok || !selfTestBuffer
			|| !EnsureBuffer(selfTestUpload, 4096, HeapType::Upload, RF_None, "memcheck self-test upload", false) || !selfTestUpload.mapped
			|| device.CreateCommandAllocator(QueueKind::Graphics, selfTestAllocator) != Result::Ok || !selfTestAllocator
			|| device.CreateCommandList(QueueKind::Graphics, selfTestAllocator.Get(), selfTestList) != Result::Ok || !selfTestList) {
			spdlog::error("[MEMCHECK] self-test: its objects could not be made");
			return;
		}
		auto* words = static_cast<uint32_t*>(selfTestUpload.mapped);
		for (uint32_t word = 0; word < 1024; ++word) words[word] = 0xA5A50000u | word;
		const auto buffer = selfTestBuffer->GetHandle();
		auto annotation = std::make_shared<ListAnnotation>();
		annotation->kind = ListKind::Passes;
		annotation->label = "memcheck self-test";
		auto& pass = annotation->passes.emplace_back();
		pass.name = "memcheck self-test";
		pass.uses.push_back({.resource = buffer, .write = true, .how = WriteKind::CopyDest, .byteOffset = 0, .byteSize = 4096});
		auto& commands = selfTestList.Get();
		commands.Recycle(selfTestAllocator.Get());
		commands.SetName("memcheck self-test");
		hooks.annotate(commands, annotation);
		hooks.passBegin(commands, 0, false);
		commands.CopyBufferRegion(buffer, 0, selfTestUpload.resource->GetHandle(), 0, 4096);
		commands.CopyBufferRegion(buffer, 8192, selfTestUpload.resource->GetHandle(), 0, 4096);
		hooks.passEnd(commands, 0);
		commands.End();
		auto queue = device.GetQueue(QueueKind::Graphics);
		CommandList submittedList = commands;
		if (queue.Submit({&submittedList, 1u}) != Result::Ok) {
			spdlog::error("[MEMCHECK] self-test: the submission failed");
			return;
		}
		spdlog::info("[MEMCHECK] self-test submitted: expect a command-undeclared error{} for 'memcheck self-test buffer' bytes 8192-12288",
			Content() ? " and an undeclared-write error" : "");
	}

	// Present: the frame boundary. Arms and disarms content checks, and runs the once-per-frame guard check outside them.
	void OnPresent() {
		const uint64_t now = frame.fetch_add(1) + 1;
		bool armedNow = false;
		if (Content()) {
			Drain();
			const uint32_t request = armRequest.exchange(0);
			std::unique_lock lock(laneMutex);
			const bool window = config.armTo > config.armFrom && now >= config.armFrom && now < config.armTo;
			if (request) armUntil = std::max(armUntil, now + request);
			const bool want = window || now < armUntil;
			if (want != armed) {
				armed = want;
				if (want) baselineFirst = true;
				Count([&](Counters& c) { c.armed = want; });
				spdlog::info("[MEMCHECK] content checks {} at frame {}", want ? "armed" : "disarmed", now);
			}
			armedNow = armed;
		}
		if (config.selfTest && !selfTestDone && clientHeap.valid() && (!Content() || armedNow)) RunSelfTest();
		if (!heapWarned && now == 600 && !clientHeap.valid()) {
			heapWarned = true;
			spdlog::error("[MEMCHECK] the client never set its buffer view ref slots: guards and content are not checked");
		}
		if (!armedNow) {
			std::scoped_lock check(checkMutex);
			if (inFlight && CompletedValue() >= inFlightValue) Complete(nullptr);
			if (!inFlight) SubmitCheck(false);
		}
		FlushDeferred(false);
		if (now % 300 == 0) {
			Counters snapshot;
			Count([&](Counters& c) { snapshot = c; });
			if (snapshot.errors || snapshot.warnings)
				spdlog::info("[MEMCHECK] frame {}: {} errors, {} warnings, {} boundaries, {} live guards ({} unchecked)", now, snapshot.errors,
					snapshot.warnings, snapshot.boundaries, snapshot.guardsLive, snapshot.guardsUnchecked);
			// The summary is kept current while the game runs, so a run that is killed or crashes still leaves one.
			WriteSummaryFile();
		}
	}

	void Shutdown() {
		selfTestList.Reset();
		selfTestAllocator.Reset();
		selfTestBuffer.Reset();
		selfTestUpload = {};
		{
			std::scoped_lock lock(laneMutex);
			quit = true;
		}
		laneSignal.notify_all();
		if (serializer.joinable()) serializer.join();
		{
			std::scoped_lock check(checkMutex);
			if (inFlight && timeline) timeline->HostWait(inFlightValue);
			inFlight = false;
		}
		FlushDeferred(true);
		WriteSummaryFile();
		{
			std::scoped_lock lock(reportMutex);
			spdlog::info("[MEMCHECK] summary: {} errors, {} warnings, {} boundaries, {} guard checks", counters.errors, counters.warnings,
				counters.boundaries, counters.guardChecks);
		}
		{
			std::scoped_lock lock(mutex);
			for (auto& [key, heap] : heaps) heap.guardBuffer.Reset();
		}
		upload = {};
		tableBuffer = {};
		out = {};
		readback = {};
		detail = {};
		pipeline.Reset();
		layout.Reset();
		list.Reset();
		allocator.Reset();
		{
			std::scoped_lock lock(laneMutex);
			for (auto& [key, lane] : lanes) lane->timeline.Reset();
		}
		timeline.Reset();
	}
};

// ---- Command list table ----------------------------------------------------------------------------------------------

void Log(CommandList* list, const Event& event) {
	if (auto* log = g_layer->FastLog(list)) log->events.push_back(event);
}

Event BufferWrite(ResourceHandle buffer, uint64_t offset, uint64_t size, const char* what) {
	Event event;
	event.resource = buffer;
	event.offset = offset;
	event.size = size;
	event.what = what;
	return event;
}

Event TextureWrite(ResourceHandle texture, uint32_t mip, uint32_t mips, uint32_t slice, uint32_t slices, const char* what) {
	Event event;
	event.texture = true;
	event.resource = texture;
	event.mip = mip;
	event.mips = mips;
	event.slice = slice;
	event.slices = slices;
	event.what = what;
	return event;
}

void cl_recycle(CommandList* list, const CommandAllocator& allocator) noexcept {
	if (auto* log = g_layer->FastLog(list)) {
		log->events.clear();
		log->annotation.reset();
	}
	NextOf(list->vt)->recycle(list, allocator);
}

Result cl_beginSecondary(CommandList* list, const SecondaryInheritance& inheritance) noexcept {
	if (auto* log = g_layer->FastLog(list)) {
		log->events.clear();
		log->annotation.reset();
	}
	return NextOf(list->vt)->beginSecondary(list, inheritance);
}

void cl_setName(CommandList* list, const char* name) noexcept {
	if (auto* log = g_layer->FastLog(list); log && name) log->name = name;
	NextOf(list->vt)->setName(list, name);
}

void cl_beginPass(CommandList* list, const PassBeginInfo& info) noexcept {
	for (uint32_t index = 0; index < info.colors.size; ++index) {
		const auto& color = info.colors.data[index];
		auto view = g_layer->ViewOf(color.rtv);
		const ResourceHandle resource = color.resource.valid() ? color.resource : view ? view->resource : ResourceHandle{};
		if (!resource.valid()) continue;
		Log(list, TextureWrite(resource, view ? view->mip : 0, view ? view->mips : UINT32_MAX, view ? view->slice : 0,
					   view ? view->slices : UINT32_MAX, "render target"));
	}
	if (const auto* depth = info.depth; depth && !depth->readOnly) {
		auto view = g_layer->ViewOf(depth->dsv);
		const ResourceHandle resource = depth->resource.valid() ? depth->resource : view ? view->resource : ResourceHandle{};
		if (resource.valid() && !(view && view->readOnly))
			Log(list, TextureWrite(resource, view ? view->mip : 0, view ? view->mips : UINT32_MAX, view ? view->slice : 0,
						   view ? view->slices : UINT32_MAX, "depth attachment"));
	}
	NextOf(list->vt)->beginPass(list, info);
}

void cl_barriers(CommandList* list, const BarrierBatch& batch) noexcept {
	for (uint32_t index = 0; index < batch.textures.size; ++index) {
		const auto& barrier = batch.textures.data[index];
		if (!barrier.discard && barrier.beforeLayout != ResourceLayout::Undefined) continue;
		Event event = TextureWrite(barrier.texture, barrier.range.baseMip, barrier.range.mipCount, barrier.range.baseLayer, barrier.range.layerCount, "discard");
		event.kind = EventKind::Start;
		Log(list, event);
	}
	for (uint32_t index = 0; index < batch.buffers.size; ++index) {
		const auto& barrier = batch.buffers.data[index];
		if (!barrier.discard) continue;
		Event event = BufferWrite(barrier.buffer, barrier.offset, barrier.size, "discard");
		event.kind = EventKind::Start;
		Log(list, event);
	}
	NextOf(list->vt)->barriers(list, batch);
}

void cl_clearRtv(CommandList* list, DescriptorSlot slot, const ClearValue& value) noexcept {
	if (auto view = g_layer->ViewOf(slot)) Log(list, TextureWrite(view->resource, view->mip, view->mips, view->slice, view->slices, "render target clear"));
	NextOf(list->vt)->clearRenderTargetViewBySlot(list, slot, value);
}

void cl_clearDsv(CommandList* list, DescriptorSlot slot, bool depth, bool stencil, float depthValue, uint8_t stencilValue) noexcept {
	if (auto view = g_layer->ViewOf(slot)) Log(list, TextureWrite(view->resource, view->mip, view->mips, view->slice, view->slices, "depth clear"));
	NextOf(list->vt)->clearDepthStencilViewBySlot(list, slot, depth, stencil, depthValue, stencilValue);
}

void LogUavClear(CommandList* list, const UavClearInfo& info) {
	const auto resource = info.resource.GetHandle();
	if (info.resource.IsTexture()) {
		auto view = g_layer->ViewOf(info.cpuVisible);
		if (!view) view = g_layer->ViewOf(info.shaderVisible);
		Log(list, TextureWrite(resource, view ? view->mip : 0, view ? view->mips : UINT32_MAX, view ? view->slice : 0,
					   view ? view->slices : UINT32_MAX, "UAV clear"));
	} else {
		Log(list, BufferWrite(resource, 0, UINT64_MAX, "UAV clear"));
	}
}

void cl_clearUavUint(CommandList* list, const UavClearInfo& info, const UavClearUint& value) noexcept {
	LogUavClear(list, info);
	NextOf(list->vt)->clearUavUint(list, info, value);
}

void cl_clearUavFloat(CommandList* list, const UavClearInfo& info, const UavClearFloat& value) noexcept {
	LogUavClear(list, info);
	NextOf(list->vt)->clearUavFloat(list, info, value);
}

void cl_copyTextureToBuffer(CommandList* list, const BufferTextureCopyFootprint& copy) noexcept {
	const uint64_t bytes = uint64_t(copy.footprint.rowPitch) * copy.footprint.height * std::max(copy.footprint.depth, 1u);
	Log(list, BufferWrite(copy.buffer, copy.footprint.offset, bytes, "texture to buffer copy"));
	NextOf(list->vt)->copyTextureToBuffer(list, copy);
}

void cl_copyBufferToTexture(CommandList* list, const BufferTextureCopyFootprint& copy) noexcept {
	Log(list, TextureWrite(copy.texture, copy.mip, 1, copy.arraySlice, 1, "buffer to texture copy"));
	NextOf(list->vt)->copyBufferToTexture(list, copy);
}

void cl_copyTextureRegion(CommandList* list, const TextureCopyRegion& destination, const TextureCopyRegion& source) noexcept {
	Log(list, TextureWrite(destination.texture, destination.mip, 1, destination.arraySlice, 1, "texture copy"));
	NextOf(list->vt)->copyTextureRegion(list, destination, source);
}

void cl_copyBufferRegion(CommandList* list, ResourceHandle destination, uint64_t destinationOffset, ResourceHandle source, uint64_t sourceOffset,
	uint64_t bytes) noexcept {
	Log(list, BufferWrite(destination, destinationOffset, bytes, "buffer copy"));
	NextOf(list->vt)->copyBufferRegion(list, destination, destinationOffset, source, sourceOffset, bytes);
}

void cl_resolveQueryData(CommandList* list, QueryPoolHandle pool, uint32_t first, uint32_t count, ResourceHandle destination, uint64_t offset) noexcept {
	Event event = BufferWrite(destination, offset, uint64_t(count) * 8, "query resolve");
	event.kind = EventKind::Resolve;
	Log(list, event);
	NextOf(list->vt)->resolveQueryData(list, pool, first, count, destination, offset);
}

void cl_executeCommands(CommandList* list, Span<CommandList* const> secondaries) noexcept {
	for (uint32_t index = 0; index < secondaries.size; ++index) {
		Event event;
		event.kind = EventKind::Execute;
		event.secondary = secondaries.data[index] ? ListKey(*secondaries.data[index]) : 0;
		Log(list, event);
	}
	NextOf(list->vt)->executeCommands(list, secondaries);
}

void FillListTable(CommandListVTable& vt, const CommandListVTable& next) {
	vt.recycle = &cl_recycle;
	vt.beginPass = &cl_beginPass;
	vt.barriers = &cl_barriers;
	if (next.clearRenderTargetViewBySlot) vt.clearRenderTargetViewBySlot = &cl_clearRtv;
	if (next.clearDepthStencilViewBySlot) vt.clearDepthStencilViewBySlot = &cl_clearDsv;
	if (next.clearUavUint) vt.clearUavUint = &cl_clearUavUint;
	if (next.clearUavFloat) vt.clearUavFloat = &cl_clearUavFloat;
	if (next.copyTextureToBuffer) vt.copyTextureToBuffer = &cl_copyTextureToBuffer;
	if (next.copyBufferToTexture) vt.copyBufferToTexture = &cl_copyBufferToTexture;
	if (next.copyTextureRegion) vt.copyTextureRegion = &cl_copyTextureRegion;
	if (next.copyBufferRegion) vt.copyBufferRegion = &cl_copyBufferRegion;
	if (next.resolveQueryData) vt.resolveQueryData = &cl_resolveQueryData;
	if (next.setName) vt.setName = &cl_setName;
	if (next.abi_version >= 8 && next.executeCommands) vt.executeCommands = &cl_executeCommands;
	if (next.abi_version >= 8 && next.beginSecondary) vt.beginSecondary = &cl_beginSecondary;
}

// ---- Queue table -------------------------------------------------------------------------------------------------------

Lane& LaneFor(Queue* queue) {
	auto& layer = *g_layer;
	if (auto* lane = layer.LaneOf(QueueKey(*queue))) return *lane;
	Queue backend = *queue;
	backend.vt = NextOf(queue->vt);
	return *layer.AddLane(backend);
}

// Runs `direct` now, or hands `op` to the serializer. In content mode a direct operation also signals the lane's timeline,
// with the next value taken under the same locks, so the values the lane signals always rise.
template <class Direct>
Result Route(Lane& lane, Op&& op, Direct&& direct) {
	auto& layer = *g_layer;
	if (!lane.timeline) return direct(nullptr);
	std::unique_lock submitLock(lane.submitMutex);
	std::unique_lock lock(layer.laneMutex);
	if (layer.SerialLocked(lane)) {
		layer.EnqueueLocked(lane, std::move(op));
		return Result::Ok;
	}
	const TimelinePoint done{lane.timeline->GetHandle(), ++lane.enqueued};
	lock.unlock();
	return direct(&done);
}

Result q_submit(Queue* queue, Span<CommandList> lists, const SubmitDesc& desc) noexcept {
	auto& layer = *g_layer;
	auto& lane = LaneFor(queue);
	const auto* next = NextOf(queue->vt);
	Op op;
	op.kind = Op::Kind::Submit;
	op.lists.assign(lists.begin(), lists.end());
	op.waits.assign(desc.waits.begin(), desc.waits.end());
	op.signals.assign(desc.signals.begin(), desc.signals.end());
	return Route(lane, std::move(op), [&](const TimelinePoint* done) {
		for (const auto& commandList : lists) {
			if (auto log = layer.LogOf(&commandList, false)) {
				layer.CheckCommands(*log, lane.kind, layer.boundary);
			} else {
				layer.Count([](Counters& c) {
					++c.listsChecked;
					++c.unannotatedLists;
				});
			}
		}
		layer.FlushDeferred(false);
		if (!done) return next->submit(queue, lists, desc);
		std::vector<TimelinePoint> signals(desc.signals.begin(), desc.signals.end());
		signals.push_back(*done);
		SubmitDesc submit = desc;
		submit.signals = {signals.data(), static_cast<uint32_t>(signals.size())};
		return next->submit(queue, lists, submit);
	});
}

Result QueuePoint(Queue* queue, const TimelinePoint& point, Op::Kind kind) {
	auto& lane = LaneFor(queue);
	const auto* next = NextOf(queue->vt);
	Op op;
	op.kind = kind;
	if (kind == Op::Kind::Signal) op.signals.push_back(point);
	else op.waits.push_back(point);
	return Route(lane, std::move(op), [&](const TimelinePoint* done) {
		const auto result = kind == Op::Kind::Signal ? next->signal(queue, point) : next->wait(queue, point);
		if (result != Result::Ok || !done) return result;
		return next->signal(queue, *done);
	});
}

Result q_signal(Queue* queue, const TimelinePoint& point) noexcept { return QueuePoint(queue, point, Op::Kind::Signal); }
Result q_wait(Queue* queue, const TimelinePoint& point) noexcept { return QueuePoint(queue, point, Op::Kind::Wait); }

QueueProgress q_progress(const Queue* queue) noexcept {
	auto& layer = *g_layer;
	auto* lane = layer.LaneOf(QueueKey(*queue));
	if (!lane || !lane->timeline) {
		const auto* next = NextOf(queue->vt);
		return next->abi_version >= 4 && next->progress ? next->progress(queue) : QueueProgress{};
	}
	std::scoped_lock lock(layer.laneMutex);
	return {lane->timeline.Get(), lane->enqueued};
}

void FillQueueTable(QueueVTable& vt, const QueueVTable&) {
	vt.submit = &q_submit;
	vt.signal = &q_signal;
	vt.wait = &q_wait;
	if (g_layer->Content()) {
		vt.progress = &q_progress;
		vt.abi_version = std::max(vt.abi_version, 4u);
	}
}

Queue WrapQueue(Queue queue) {
	if (!queue) return queue;
	g_layer->AddLane(queue);
	queue.vt = g_layer->queueTables.Wrap(queue.vt, FillQueueTable);
	return queue;
}

// ---- Swapchain and resource tables ------------------------------------------------------------------------------------

Result sc_present(Swapchain* swapchain, bool vsync, const PresentSyncDesc* sync) noexcept {
	g_layer->OnPresent();
	return NextOf(swapchain->vt)->present(swapchain, vsync, sync);
}

void FillSwapchainTable(SwapchainVTable& vt, const SwapchainVTable&) { vt.present = &sc_present; }

void r_setName(Resource* resource, const char* name) noexcept {
	g_layer->SetName(resource->GetHandle(), name);
	NextOf(resource->vt)->setName(resource, name);
}

void FillResourceTable(ResourceVTable& vt, const ResourceVTable& next) {
	if (next.setName) vt.setName = &r_setName;
}

// ---- Device table ------------------------------------------------------------------------------------------------------

Result d_createCommandList(Device* device, QueueKind kind, CommandAllocator allocator, CommandListPtr& out) noexcept {
	const auto result = g_layer->next->createCommandList(device, kind, allocator, out);
	if (result == Result::Ok && out) out.Get().vt = g_layer->listTables.Wrap(out.Get().vt, FillListTable);
	return result;
}

Result d_createSecondaryCommandList(Device* device, QueueKind kind, CommandAllocator allocator, CommandListPtr& out) noexcept {
	const auto result = g_layer->next->createSecondaryCommandList(device, kind, allocator, out);
	if (result == Result::Ok && out) out.Get().vt = g_layer->listTables.Wrap(out.Get().vt, FillListTable);
	return result;
}

void d_destroyCommandList(DeviceDeletionContext* context, CommandList* list) noexcept {
	if (list && list->impl) g_layer->DropLog(ListKey(*list));
	g_layer->next->destroyCommandList(context, list);
}

Queue d_getQueue(Device* device, QueueKind kind) noexcept { return WrapQueue(g_layer->next->getQueue(device, kind)); }

Result d_createQueue(Device* device, QueueKind kind, const char* name, Queue& out) noexcept {
	const auto result = g_layer->next->createQueue(device, kind, name, out);
	if (result == Result::Ok) out = WrapQueue(out);
	return result;
}

Result d_createSwapchain(Device* device, void* hwnd, uint32_t width, uint32_t height, Format format, uint32_t buffers, bool tearing, SwapchainPtr& out) noexcept {
	const auto result = g_layer->next->createSwapchain(device, hwnd, width, height, format, buffers, tearing, out);
	if (result == Result::Ok && out) out.Get().vt = g_layer->swapchainTables.Wrap(out.Get().vt, FillSwapchainTable);
	return result;
}

Result d_createSwapchainFromDesc(Device* device, const SwapchainDesc& desc, SwapchainPtr& out) noexcept {
	const auto result = g_layer->next->createSwapchainFromDesc(device, desc, out);
	if (result == Result::Ok && out) out.Get().vt = g_layer->swapchainTables.Wrap(out.Get().vt, FillSwapchainTable);
	return result;
}

Result d_createCommittedResource(Device* device, const ResourceDesc& desc, ResourcePtr& out) noexcept {
	const auto result = g_layer->next->createCommittedResource(device, desc, out);
	if (result == Result::Ok && out) {
		g_layer->Register(out.Get(), desc, {}, 0, false);
		out.Get().vt = g_layer->resourceTables.Wrap(out.Get().vt, FillResourceTable);
	}
	return result;
}

Result d_createPlacedResource(Device* device, HeapHandle heap, uint64_t offset, const ResourceDesc& desc, ResourcePtr& out) noexcept {
	const auto result = g_layer->next->createPlacedResource(device, heap, offset, desc, out);
	if (result == Result::Ok && out) {
		g_layer->Register(out.Get(), desc, heap, offset, true);
		out.Get().vt = g_layer->resourceTables.Wrap(out.Get().vt, FillResourceTable);
	}
	return result;
}

Result d_createHeap(const Device* device, const HeapDesc& desc, HeapPtr& out) noexcept {
	const auto result = g_layer->next->createHeap(device, desc, out);
	if (result == Result::Ok && out) {
		HeapInfo info;
		info.handle = out->GetHandle();
		info.bytes = desc.sizeBytes;
		info.type = desc.memory;
		if (desc.debugName) info.name = desc.debugName;
		std::scoped_lock lock(g_layer->mutex);
		g_layer->heaps[KeyOf(info.handle)] = std::move(info);
	}
	return result;
}

void d_destroyBuffer(DeviceDeletionContext* context, ResourceHandle handle) noexcept {
	g_layer->Unregister(handle);
	g_layer->Destroy({Deferred::Kind::Buffer, *context, KeyOf(handle)});
}

void d_destroyTexture(DeviceDeletionContext* context, ResourceHandle handle) noexcept {
	g_layer->Unregister(handle);
	g_layer->Destroy({Deferred::Kind::Texture, *context, KeyOf(handle)});
}

void d_destroyHeap(DeviceDeletionContext* context, HeapHandle handle) noexcept {
	// The heap's guard view goes just before the heap, once no check reads it.
	auto guardBuffer = std::make_shared<ResourcePtr>();
	{
		std::scoped_lock lock(g_layer->mutex);
		if (const auto found = g_layer->heaps.find(KeyOf(handle)); found != g_layer->heaps.end()) {
			*guardBuffer = std::move(found->second.guardBuffer);
			g_layer->heaps.erase(found);
			++g_layer->generation;
		}
	}
	Deferred item{Deferred::Kind::Heap, *context, KeyOf(handle)};
	if (*guardBuffer) item.hold = std::move(guardBuffer);
	g_layer->Destroy(std::move(item));
}

Result d_createTimeline(Device* device, uint64_t initial, const char* name, bool shared, TimelinePtr& out) noexcept {
	const auto result = g_layer->next->createTimeline(device, initial, name, shared, out);
	if (result == Result::Ok && out) {
		std::scoped_lock lock(g_layer->mutex);
		g_layer->timelines[KeyOf(out->GetHandle())] = out.Get();
	}
	return result;
}

void d_destroyTimeline(DeviceDeletionContext* context, TimelineHandle handle) noexcept {
	{
		std::scoped_lock lock(g_layer->mutex);
		g_layer->timelines.erase(KeyOf(handle));
	}
	g_layer->next->destroyTimeline(context, handle);
}

Result d_createRenderTargetView(Device* device, DescriptorSlot slot, const ResourceHandle& resource, const RtvDesc& desc) noexcept {
	g_layer->RecordView(slot, resource, desc.range.baseMip, desc.range.mipCount, desc.range.baseLayer, desc.range.layerCount, false);
	return g_layer->next->createRenderTargetView(device, slot, resource, desc);
}

Result d_createDepthStencilView(Device* device, DescriptorSlot slot, const ResourceHandle& resource, const DsvDesc& desc) noexcept {
	g_layer->RecordView(slot, resource, desc.range.baseMip, desc.range.mipCount, desc.range.baseLayer, desc.range.layerCount,
		desc.readOnlyDepth && desc.readOnlyStencil);
	return g_layer->next->createDepthStencilView(device, slot, resource, desc);
}

Result d_createUnorderedAccessView(Device* device, DescriptorSlot slot, const ResourceHandle& resource, const UavDesc& desc) noexcept {
	uint32_t mip = 0, slice = 0, slices = UINT32_MAX;
	switch (desc.dimension) {
	case UavDim::Texture1D: mip = desc.texture1D.mipSlice; break;
	case UavDim::Texture1DArray: mip = desc.texture1DArray.mipSlice; slice = desc.texture1DArray.firstArraySlice; slices = desc.texture1DArray.arraySize; break;
	case UavDim::Texture2D: mip = desc.texture2D.mipSlice; break;
	case UavDim::Texture2DArray: mip = desc.texture2DArray.mipSlice; slice = desc.texture2DArray.firstArraySlice; slices = desc.texture2DArray.arraySize; break;
	case UavDim::Texture3D: mip = desc.texture3D.mipSlice; break;
	default: break;
	}
	g_layer->RecordView(slot, resource, mip, desc.dimension == UavDim::Buffer ? UINT32_MAX : 1, slice, slices, false);
	return g_layer->next->createUnorderedAccessView(device, slot, resource, desc);
}

void d_setNameBuffer(Device* device, ResourceHandle handle, const char* name) noexcept {
	g_layer->SetName(handle, name);
	g_layer->next->setNameBuffer(device, handle, name);
}

void d_setNameTexture(Device* device, ResourceHandle handle, const char* name) noexcept {
	g_layer->SetName(handle, name);
	g_layer->next->setNameTexture(device, handle, name);
}

Result d_setBufferViewRefSlots(Device* device, DescriptorHeapHandle heap, const BufferViewRefSlotSource& source) noexcept {
	const auto result = g_layer->next->setBufferViewRefSlots(device, heap, source);
	if (result == Result::Ok) {
		std::scoped_lock lock(g_layer->checkMutex);
		g_layer->clientHeap = heap;
	}
	return result;
}

Result d_deviceWaitIdle(Device* device) noexcept {
	if (g_layer->Content()) g_layer->Drain();
	return g_layer->next->deviceWaitIdle(device);
}

void d_destroyDevice(Device* device) noexcept {
	auto* layer = g_layer;
	SetActive(nullptr);
	layer->next->deviceWaitIdle(&layer->nextDevice);
	layer->Shutdown();
	const auto* next = layer->next;
	detail::DeviceLayer().store(nullptr, std::memory_order_release);
	device->vt = next;
	device->deletionContext.vt = next;
	next->destroyDevice(device);
	// Wrapped tables stay alive: handles copied before may still name them.
}

// ---- Hooks -------------------------------------------------------------------------------------------------------------

void h_annotate(const CommandList& list, std::shared_ptr<const ListAnnotation> annotation) noexcept {
	if (auto* log = g_layer->FastLog(&list)) log->annotation = std::move(annotation);
}

void h_passBegin(const CommandList& list, uint32_t pass, bool skipped) noexcept {
	Event event;
	event.kind = EventKind::PassBegin;
	event.pass = pass;
	event.skipped = skipped;
	if (auto* log = g_layer->FastLog(&list)) log->events.push_back(event);
}

void h_passEnd(const CommandList& list, uint32_t pass) noexcept {
	Event event;
	event.kind = EventKind::PassEnd;
	event.pass = pass;
	if (auto* log = g_layer->FastLog(&list)) log->events.push_back(event);
}

uint64_t h_registerSubrange(ResourceHandle, uint64_t, uint64_t, uint64_t, const char*) noexcept { return 0; }
void h_unregisterSubrange(uint64_t) noexcept {}

void h_declareFeedback(ResourceHandle resource) noexcept { g_layer->Declare(resource, true, nullptr); }

void h_declareOwner(ResourceHandle resource, const char* pass) noexcept {
	if (pass) g_layer->Declare(resource, false, pass);
}

void o_placed(void*, HeapHandle heap, uint64_t offset, uint64_t size, uint64_t, uint64_t after) noexcept { g_layer->Placed(heap, offset, size, after); }
void o_freed(void*, HeapHandle heap, uint64_t offset) noexcept { g_layer->Freed(heap, offset); }

} // namespace

bool Install(Device& device, const Config& config, std::string& reason) noexcept {
	if (config.mode == Mode::Off) {
		reason = "memcheck is off";
		return false;
	}
	if (g_layer) {
		reason = "a memcheck layer is already installed";
		return false;
	}
	if (!device || !device.vt) {
		reason = "no device";
		return false;
	}
	auto* layer = new Layer(config, device);
	g_layer = layer;
	auto& table = layer->table;
	const auto* next = layer->next;
	table = *next;
	table.createCommandList = &d_createCommandList;
	if (next->abi_version >= 14 && next->createSecondaryCommandList) table.createSecondaryCommandList = &d_createSecondaryCommandList;
	table.destroyCommandList = &d_destroyCommandList;
	table.getQueue = &d_getQueue;
	table.createQueue = &d_createQueue;
	table.createSwapchain = &d_createSwapchain;
	if (next->abi_version >= 17 && next->createSwapchainFromDesc) table.createSwapchainFromDesc = &d_createSwapchainFromDesc;
	table.createCommittedResource = &d_createCommittedResource;
	table.createPlacedResource = &d_createPlacedResource;
	table.createHeap = &d_createHeap;
	table.destroyBuffer = &d_destroyBuffer;
	table.destroyTexture = &d_destroyTexture;
	table.destroyHeap = &d_destroyHeap;
	table.createTimeline = &d_createTimeline;
	table.destroyTimeline = &d_destroyTimeline;
	table.createRenderTargetView = &d_createRenderTargetView;
	table.createDepthStencilView = &d_createDepthStencilView;
	table.createUnorderedAccessView = &d_createUnorderedAccessView;
	if (next->setNameBuffer) table.setNameBuffer = &d_setNameBuffer;
	if (next->setNameTexture) table.setNameTexture = &d_setNameTexture;
	if (next->abi_version >= 20 && next->setBufferViewRefSlots) table.setBufferViewRefSlots = &d_setBufferViewRefSlots;
	table.deviceWaitIdle = &d_deviceWaitIdle;
	table.destroyDevice = &d_destroyDevice;

	layer->observer.placed = &o_placed;
	layer->observer.freed = &o_freed;
	auto& hooks = layer->hooks;
	hooks.annotate = &h_annotate;
	hooks.passBegin = &h_passBegin;
	hooks.passEnd = &h_passEnd;
	hooks.registerSubrange = &h_registerSubrange;
	hooks.unregisterSubrange = &h_unregisterSubrange;
	hooks.declareFeedback = &h_declareFeedback;
	hooks.declareOwner = &h_declareOwner;
	hooks.allocatorMargin = (config.guardMargin + 255) & ~uint64_t(255);
	hooks.allocatorObserver = hooks.allocatorMargin ? &layer->observer : nullptr;
	hooks.serial = config.mode == Mode::Content;
	detail::Arena().store(&g_arena, std::memory_order_release);
	layer->layerTable = {&layer->table, next};
	detail::DeviceLayer().store(&layer->layerTable, std::memory_order_release);
	device.vt = &layer->table;
	device.deletionContext.vt = &layer->table;
	layer->OpenDump();
	if (config.mode == Mode::Content) layer->serializer = std::thread([layer] { layer->SerializerLoop(); });
	SetActive(&layer->hooks);
	spdlog::info("[MEMCHECK] installed: mode {}, guard margin {} bytes, stop {}, dump folder '{}'",
		config.mode == Mode::Content ? "content" : "guards", hooks.allocatorMargin,
		config.stop == Stop::Collect ? "collect" : config.stop == Stop::First ? "first" : "break", config.dumpDir);
	return true;
}

void Arm(uint32_t frames) noexcept {
	if (g_layer && g_layer->Content()) g_layer->armRequest.store(std::max(frames, 1u));
}

Counters GetCounters() noexcept {
	if (!g_layer) return {};
	std::scoped_lock lock(g_layer->reportMutex);
	return g_layer->counters;
}

void WriteSummary() noexcept {
	if (g_layer) g_layer->WriteSummaryFile();
}

}
