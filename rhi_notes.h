#pragma once

#include <cstdint>
#include <string_view>

#include "rhi.h"

// What a thread's recording commands were given, for a tool that asks (Vulkan backend). A sink set on the recording thread is told the
// render areas, viewports, scissors, push constants, group counts and copy sizes of every command recorded while it is set. Without one,
// a command pays one thread-local load. Secondary lists recorded on other threads are not told.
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
		virtual void Copy(uint32_t a_width, uint32_t a_height) noexcept = 0;

	protected:
		~Sink() = default;
	};

	// The calling thread's sink, null without one.
	inline Sink*& Current() noexcept {
		thread_local constinit Sink* sink = nullptr;
		return sink;
	}

	// Sets the thread's sink for a scope.
	class Scope {
	public:
		explicit Scope(Sink* a_sink) noexcept :
			previous(Current()) { Current() = a_sink; }
		~Scope() { Current() = previous; }
		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		Sink* previous;
	};
}
