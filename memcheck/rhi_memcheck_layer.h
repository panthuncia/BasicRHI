#pragma once

// The memory write validation layer (BasicRHI::MemCheck). It sits in front of a device's backend by replacing the device's
// table, and checks what each submitted command list wrote against what the list declared (rhi_memcheck.h):
// - guards: every allocation in the allocator's blocks gets a pad after it, filled with a pattern that names the owner, and
//   hashed on the GPU once per frame (or after every list while content checks run);
// - commands: copies, clears and attachment stores are checked on the CPU against the enclosing pass's declared writes;
// - content: while armed, one GPU operation runs at a time and, after each list, the GPU hashes every device-local buffer in
//   4 KiB tiles; a tile that changed without a declared write is reported.
// Findings go to the log ("[MEMCHECK] error: ...") and to findings.jsonl and summary.json in the dump folder.

#include <cstdint>
#include <string>
#include <vector>

#include "../rhi.h"
#include "../rhi_memcheck.h"

namespace rhi::memcheck {

	enum class Mode : uint8_t {
		Off,
		// Guards and command checks only. No serializer; guards are checked once per frame at Present.
		Guards,
		// Everything: content checks run while armed (Arm, or the frame window), one GPU operation at a time.
		Content,
	};

	enum class Stop : uint8_t {
		// Log and write findings, keep running.
		Collect,
		// At the first error: write it and the summary, then call Config::fatal.
		First,
		// As First, but break into an attached debugger on the serializer thread first.
		Break,
	};

	struct Config {
		Mode mode = Mode::Off;
		Stop stop = Stop::Collect;
		// Bytes of pattern after every allocation in an allocator block.
		uint64_t guardMargin = 4096;
		// Content checks run for presents [armFrom, armTo), counted from the first present. 0, 0: only Arm arms them.
		uint64_t armFrom = 0, armTo = 0;
		// Writes by lists that reach a queue with no annotation are errors; otherwise warnings.
		bool strictForeign = false;
		// Where findings.jsonl and summary.json go. Empty: nothing is written.
		std::string dumpDir;
		// Resource name globs ('*' and '?'): excluded from content checks, and the only resources checked when not empty.
		std::vector<std::string> exclude;
		std::vector<std::string> resources;
		// Seconds without a runnable operation before the serializer logs the heads of its lanes.
		uint32_t stallSeconds = 5;
		// Runs the self-test once: a pass that declares one range of a buffer and writes another (at the first present, or
		// the first armed one in Mode::Content).
		bool selfTest = false;
		// Called once with a one-line message when Stop::First or Stop::Break meets an error. Null: nothing more happens.
		void (*fatal)(const char* message) noexcept = nullptr;
	};

	struct Counters {
		uint64_t errors = 0, warnings = 0, findings = 0;
		uint64_t boundaries = 0, guardChecks = 0, guardsLive = 0, guardsUnchecked = 0;
		uint64_t itemsChecked = 0, bytesChecked = 0;
		uint64_t listsChecked = 0, unannotatedLists = 0;
		// Findings of the self-test's buffer: reported apart, never errors.
		uint64_t selfTestFindings = 0;
		bool armed = false;
	};

	/**
	 * @brief Installs the layer on `device` (a native Vulkan device, before anything copies it) and sets the hooks active.
	 * Returns false with a reason when it cannot: wrong backend, a layer already installed, or Mode::Off.
	 */
	bool Install(Device& device, const Config& config, std::string& reason) noexcept;
	/** @brief Arms content checks for the next `frames` presents. Mode::Content only. */
	void Arm(uint32_t frames) noexcept;
	/** @brief The running counts. Any thread. */
	Counters GetCounters() noexcept;
	/** @brief Writes summary.json now (it is also written when the device is destroyed). */
	void WriteSummary() noexcept;

}
