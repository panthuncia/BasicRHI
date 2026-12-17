#pragma once

// Memory write validation ("memcheck"): the types a renderer uses to tell the memcheck layer (BasicRHI::MemCheck, in
// memcheck/) what its command lists may write, and the hook table the layer installs. Without BASICRHI_ENABLE_MEMCHECK the
// table is always null and every call site folds away. With it, the table is null until the layer is installed on a device
// and switched on, so a call site costs one atomic load.

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "rhi.h"

#ifndef BASICRHI_ENABLE_MEMCHECK
#define BASICRHI_ENABLE_MEMCHECK 0
#endif

namespace rhi::ma { struct GuardObserver; }

namespace rhi::memcheck {

	// How a pass declares it writes a resource.
	enum class WriteKind : uint8_t { Unknown, UnorderedAccess, RenderTarget, DepthStencil, CopyDest, Clear, Resolve };

	// One declared use of a resource by a pass or a list. Textures use the subresource range, buffers the byte range.
	struct DeclaredUse {
		ResourceHandle resource{};
		bool write = false;
		WriteKind how = WriteKind::Unknown;
		uint32_t mip = 0, mips = UINT32_MAX, slice = 0, slices = UINT32_MAX, aspects = 0;
		uint64_t byteOffset = 0, byteSize = UINT64_MAX;
		// The pass's first use of an aliased transient: whatever the memory held before is not the resource's.
		bool startsContents = false;
	};

	// One pass recorded in a list, in recording order.
	struct PassAnnotation {
		std::string name;
		uint32_t epoch = UINT32_MAX, batch = UINT32_MAX;
		uint64_t frame = 0;
		QueueKind queue = QueueKind::Graphics;
		// mayNotWrite: the pass may skip its writes. atExecution: recorded at submission. thirdParty: a library records
		// part of it (an upscaler), so a finding in it is listed apart.
		bool mayNotWrite = false, atExecution = false, thirdParty = false;
		std::vector<DeclaredUse> uses;
	};

	// What kind of work a list holds. A list that reaches a queue with no annotation counts as Foreign.
	enum class ListKind : uint8_t { Passes, EntryBarriers, ExternalClient, Upload, Relocation, Poison, Readback, Present, Foreign };

	struct ListAnnotation {
		ListKind kind = ListKind::Foreign;
		// Where it was submitted from, for lists with no pass.
		std::string label;
		std::vector<PassAnnotation> passes;
		// The declared accesses of a list with no pass (an external client, an upload, a relocation).
		std::vector<DeclaredUse> accesses;
	};

	// The layer's entry points for renderers. Every member is set while the table is active.
	struct Hooks {
		// Attaches what a list declares. Call it once per recording, before or while the list is recorded.
		void (*annotate)(const CommandList&, std::shared_ptr<const ListAnnotation>) noexcept = nullptr;
		// Pass markers in the list's command log: the commands between them belong to pass `passIndex` of the annotation.
		// skipped: the pass records only its barriers this time, so it must change nothing.
		void (*passBegin)(const CommandList&, uint32_t passIndex, bool skipped) noexcept = nullptr;
		void (*passEnd)(const CommandList&, uint32_t passIndex) noexcept = nullptr;
		// A range a sub-allocator hands out inside one buffer, with `pad` bytes it keeps free on each side. Returns an id
		// for unregisterSubrange, 0 when the range is not tracked.
		uint64_t (*registerSubrange)(ResourceHandle parent, uint64_t offset, uint64_t size, uint64_t pad, const char* owner) noexcept = nullptr;
		void (*unregisterSubrange)(uint64_t id) noexcept = nullptr;
		// A feedback buffer: shaders of any pass write it unordered, and only a copy or the host reads it, needing no order with
		// them. Its shader writes need no declaration. Copies, clears and attachments into it still do.
		void (*declareFeedback)(ResourceHandle resource) noexcept = nullptr;
		// A resource outside the graph that only pass `pass` uses, starting its contents each time (a pass's own scratch). Its
		// writes in that pass need no declaration. Writes in any other pass are findings.
		void (*declareOwner)(ResourceHandle resource, const char* pass) noexcept = nullptr;
		// Bytes a sub-allocator leaves on each side of a range, and an alias planner on each side of a placement. 0 when off.
		uint64_t subrangePad = 0;
		uint64_t aliasPad = 0;
		// What an allocator made on the layer's device takes: a margin around every allocation in its blocks, and the observer
		// that is told where each allocation went (rhi::ma::AllocatorDesc::guard).
		uint64_t allocatorMargin = 0;
		const ma::GuardObserver* allocatorObserver = nullptr;
		// One GPU operation at a time while content checks run: hosts should put every pass in a batch of its own and run
		// compute on the graphics queue.
		bool serial = false;
	};

	// A table the layer puts in front of a backend's queue, list, swapchain or resource table: its own entries, then the
	// backend's table they forward to.
	template <class VT>
	struct WrappedTable {
		VT vt;
		const VT* next = nullptr;
	};

#if BASICRHI_ENABLE_MEMCHECK
	namespace detail {
		inline std::atomic<const Hooks*>& ActiveHooks() noexcept {
			static std::atomic<const Hooks*> hooks{ nullptr };
			return hooks;
		}
		// The backend table a layer device table forwards to, so that backend entry points that only take their own devices
		// accept a layered one.
		struct LayerTable { const DeviceVTable* layer = nullptr; const DeviceVTable* next = nullptr; };
		inline std::atomic<const LayerTable*>& DeviceLayer() noexcept {
			static std::atomic<const LayerTable*> table{ nullptr };
			return table;
		}
	}
	/** @brief The installed layer's hooks; null when no layer is installed or it is switched off. */
	inline const Hooks* Active() noexcept { return detail::ActiveHooks().load(std::memory_order_acquire); }
	/** @brief Sets the active hooks. The layer calls it; the table must outlive every caller. */
	inline void SetActive(const Hooks* hooks) noexcept { detail::ActiveHooks().store(hooks, std::memory_order_release); }
	/** @brief The backend device table behind `vt`: `vt` itself unless it is the memcheck layer's. */
	namespace detail {
		// The memory the layer's WrappedTables live in, so that telling one from a backend's table is a range check.
		struct WrapArena { const unsigned char* begin = nullptr; const unsigned char* end = nullptr; };
		inline std::atomic<const WrapArena*>& Arena() noexcept {
			static std::atomic<const WrapArena*> arena{ nullptr };
			return arena;
		}
	}
	/**
	 * @brief The backend table behind `vt`: `vt` itself unless it is one the layer wrapped. Backend code that knows its objects by
	 * their table (interop queries) compares this one.
	 */
	template <class VT>
	inline const VT* BackendTable(const VT* vt) noexcept {
		const auto* arena = detail::Arena().load(std::memory_order_acquire);
		const auto* bytes = reinterpret_cast<const unsigned char*>(vt);
		if (!arena || bytes < arena->begin || bytes >= arena->end) return vt;
		return reinterpret_cast<const WrappedTable<VT>*>(vt)->next;
	}
	inline const DeviceVTable* BackendDeviceVTable(const DeviceVTable* vt) noexcept {
		const auto* table = detail::DeviceLayer().load(std::memory_order_acquire);
		return table && vt == table->layer ? table->next : vt;
	}
#else
	constexpr const Hooks* Active() noexcept { return nullptr; }
	inline void SetActive(const Hooks*) noexcept {}
	constexpr const DeviceVTable* BackendDeviceVTable(const DeviceVTable* vt) noexcept { return vt; }
	template <class VT>
	constexpr const VT* BackendTable(const VT* vt) noexcept { return vt; }
#endif

}
