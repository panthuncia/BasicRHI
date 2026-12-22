#pragma once

#include <atomic>
#include <cstdint>
#include <string_view>

#include "rhi.h"

// What the calls of this API were given, for a tool that asks. The notes are taken in the API's own inline functions, so every backend
// gives the same ones. rhi.h includes this header.
//
// - Sink: the commands of a list, told to the thread that records them.
// - ListSinks: the sinks of the lists no thread sink covers, for a tool that wants every list.
// - SubmitSink: what goes to the queues.
//
// Without a tool, a command pays one thread-local load and one relaxed load, and a submission one load.
namespace rhi::notes {
	struct Sink {
		virtual void Pass(const PassBeginInfo& a_pass) noexcept = 0;
		virtual void Area(const Viewport& a_viewport) noexcept = 0;
		virtual void Scissor(const ScissorRect& a_scissor) noexcept = 0;
		virtual void Push(const uint32_t* a_words, uint32_t a_count) noexcept = 0;
		virtual void Dispatch(uint32_t a_x, uint32_t a_y, uint32_t a_z) noexcept = 0;
		// A dispatch or draw whose counts a buffer holds. A caller that knows where the host writes them says so first (Source).
		virtual void Indirect() noexcept = 0;
		// The next Indirect reads four words at a_offset of the host-written block a_block.
		virtual void Source(std::string_view a_block, uint32_t a_offset, bool a_draw) noexcept = 0;
		// The size of the CopyTexture before it, with an extent of 0 resolved. The backends tell it.
		virtual void Copy(uint32_t a_width, uint32_t a_height) noexcept = 0;

		// The rest is optional. The calls that carry more than one of the above forward to it by default.
		virtual void EndPass() noexcept {}
		virtual void Viewports(Span<const Viewport> a_viewports) noexcept { Area(a_viewports.data[0]); }
		virtual void Scissors(Span<const ScissorRect> a_scissors) noexcept { Scissor(a_scissors.data[0]); }
		virtual void PushConstants(uint32_t /*a_set*/, uint32_t /*a_binding*/, uint32_t /*a_offset*/, const uint32_t* a_words, uint32_t a_count) noexcept {
			Push(a_words, a_count);
		}
		virtual void ExecuteIndirect(CommandSignatureHandle, ResourceHandle /*a_arguments*/, uint64_t /*a_argumentOffset*/, ResourceHandle /*a_count*/,
			uint64_t /*a_countOffset*/, uint32_t /*a_maxCount*/) noexcept {
			Indirect();
		}
		virtual void PreprocessIndirect(CommandSignatureHandle, ResourceHandle /*a_arguments*/, uint64_t /*a_argumentOffset*/, ResourceHandle /*a_count*/,
			uint64_t /*a_countOffset*/, uint32_t /*a_maxCount*/) noexcept {}
		virtual void Layout(PipelineLayoutHandle) noexcept {}
		virtual void Pipeline(PipelineHandle) noexcept {}
		virtual void Heaps(DescriptorHeapHandle /*a_resources*/, DescriptorHeapHandle /*a_samplers*/) noexcept {}
		virtual void VertexBuffers(uint32_t /*a_first*/, Span<const VertexBufferView>) noexcept {}
		virtual void IndexBuffer(const IndexBufferView&) noexcept {}
		virtual void Topology(PrimitiveTopology) noexcept {}
		virtual void StencilRef(uint32_t) noexcept {}
		virtual void BlendFactor(const float* /*a_rgba*/) noexcept {}
		virtual void Draw(uint32_t /*a_vertices*/, uint32_t /*a_instances*/, uint32_t /*a_firstVertex*/, uint32_t /*a_firstInstance*/) noexcept {}
		virtual void DrawIndexed(uint32_t /*a_indices*/, uint32_t /*a_instances*/, uint32_t /*a_firstIndex*/, int32_t /*a_vertexOffset*/, uint32_t /*a_firstInstance*/) noexcept {}
		virtual void DispatchMesh(uint32_t /*a_x*/, uint32_t /*a_y*/, uint32_t /*a_z*/) noexcept {}
		virtual void TraceRays(const RayTracingDispatchDesc&) noexcept {}
		virtual void TraceRaysIndirect(const RayTracingDispatchIndirectDesc&) noexcept {}
		virtual void BuildAccelerationStructures(Span<const AccelerationStructureBuildDesc>) noexcept {}
		virtual void CopyAccelerationStructure(const AccelerationStructureCopyDesc&) noexcept {}
		virtual void ClearRenderTarget(DescriptorSlot, const ClearValue&) noexcept {}
		virtual void ClearDepthStencil(DescriptorSlot, bool /*a_depth*/, bool /*a_stencil*/, float /*a_depthValue*/, uint8_t /*a_stencilValue*/) noexcept {}
		virtual void ClearUav(const UavClearInfo&, const uint32_t* /*a_words*/, bool /*a_float*/) noexcept {}
		virtual void CopyTexture(const TextureCopyRegion& /*a_to*/, const TextureCopyRegion& /*a_from*/) noexcept {}
		virtual void CopyBuffer(ResourceHandle /*a_to*/, uint64_t /*a_toOffset*/, ResourceHandle /*a_from*/, uint64_t /*a_fromOffset*/, uint64_t /*a_bytes*/) noexcept {}
		virtual void CopyTextureBuffer(const BufferTextureCopyFootprint&, bool /*a_toTexture*/) noexcept {}
		virtual void Barriers(const BarrierBatch&) noexcept {}
		virtual void ExecuteLists(Span<CommandList* const>) noexcept {}
		// Work of another kind, which only its name describes: a work graph, a micromap build, an acceleration structure operation.
		virtual void Other(const char* /*a_what*/, uint32_t /*a_count*/) noexcept {}
		// Commands this API does not see: a caller took the list's native handle (a_what null), or a caller names what it records through
		// one and the resources that work touches.
		virtual void Opaque(const char* /*a_what*/, Span<const ResourceHandle>) noexcept {}
		// The sink of a command the scope's thread records into another list than the scope's (Scope's a_list).
		virtual Sink* OtherList(const CommandList&) noexcept { return this; }

	protected:
		~Sink() = default;
	};

	struct ThreadSink {
		Sink* sink = nullptr;
		CommandListHandle list{};  // the list the sink is for; not valid: every list the thread records
	};
	inline ThreadSink& Thread() noexcept {
		thread_local constinit ThreadSink sink{};
		return sink;
	}
	// The calling thread's sink, null without one.
	inline Sink*& Current() noexcept { return Thread().sink; }

	// Sets the thread's sink for a scope.
	class Scope {
	public:
		explicit Scope(Sink* a_sink, CommandListHandle a_list = {}) noexcept :
			previous(Thread()) { Thread() = { a_sink, a_list }; }
		~Scope() { Thread() = previous; }
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		ThreadSink previous;
	};

	// The sinks of lists recorded without a thread sink. Any thread, for as long as it is set and after: a thread may still be in a call
	// when it is cleared, so it is never destroyed.
	struct ListSinks {
		// The list was reset and records from its start.
		virtual void Begun(const CommandList& a_list) noexcept = 0;
		virtual Sink* Of(const CommandList& a_list) noexcept = 0;
		virtual void Ended(const CommandList& a_list) noexcept = 0;

	protected:
		~ListSinks() = default;
	};
	inline std::atomic<ListSinks*>& Lists() noexcept {
		static constinit std::atomic<ListSinks*> lists{ nullptr };
		return lists;
	}

	// What goes to the queues, told on the submitting thread before the call. Never destroyed, like ListSinks.
	struct SubmitSink {
		virtual void Submit(const Queue& a_queue, Span<CommandList> a_lists, const SubmitDesc& a_desc) noexcept = 0;
		virtual void Signal(const Queue& a_queue, const TimelinePoint& a_point) noexcept = 0;
		virtual void Wait(const Queue& a_queue, const TimelinePoint& a_point) noexcept = 0;
		virtual void Present(const Swapchain& a_swapchain, const PresentSyncDesc* a_sync) noexcept = 0;
		// A backend submits to a native queue without a Submit of the API around it. a_what is the backend's name for its own work, or
		// null when the backend's submit was called past the API.
		virtual void Backend(QueueKind /*a_queue*/, const char* /*a_what*/) noexcept {}

	protected:
		~SubmitSink() = default;
	};
	inline std::atomic<SubmitSink*>& Submissions() noexcept {
		static constinit std::atomic<SubmitSink*> sink{ nullptr };
		return sink;
	}

	// Whether the calling thread is inside Queue::Submit, whose sink knows the submission.
	inline bool& Submitting() noexcept {
		thread_local constinit bool submitting = false;
		return submitting;
	}
	class SubmitScope {
	public:
		SubmitScope() noexcept :
			before(Submitting()) { Submitting() = true; }
		~SubmitScope() { Submitting() = before; }
		SubmitScope(const SubmitScope&) = delete;
		SubmitScope& operator=(const SubmitScope&) = delete;

	private:
		bool before;
	};
	// Every backend calls it where it submits to a native queue.
	inline void NativeSubmit(QueueKind a_queue, const char* a_what = nullptr) noexcept {
		auto* sink = Submissions().load(std::memory_order_acquire);
		if (sink && (a_what || !Submitting())) sink->Backend(a_queue, a_what);
	}

	// The sink of a command on a_list, or null.
	inline Sink* For(const CommandList& a_list) noexcept {
		const auto& thread = Thread();
		if (thread.sink) return !thread.list.valid() || thread.list == a_list.GetHandle() ? thread.sink : thread.sink->OtherList(a_list);
		auto* const lists = Lists().load(std::memory_order_acquire);
		return lists ? lists->Of(a_list) : nullptr;
	}

	// Names work the caller records into a_list through its native handle, and what it touches.
	inline void Opaque(const CommandList& a_list, const char* a_what, Span<const ResourceHandle> a_touched) noexcept {
		if (auto* sink = For(a_list)) sink->Opaque(a_what, a_touched);
	}
}
