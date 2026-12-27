#pragma once

// The files Device::OpenPipelineCache keeps on disk: measuring and removing them, and trimming the ones no device uses any more.
//
// Vulkan keeps one set of files per device configuration, named after the host's path: `<stem>.dev<16 hex digits><extension>`, with
// `.binaries` or `.identifiers` stores beside it. D3D12 keeps one file at the path itself. Each set has a `.used` file: its time is the
// set's last use, and a device holds it open while it uses the set, so another process can tell a set in use.
//
// Only regular files directly in the path's folder with exactly such a name are ever touched. A link is left alone, never followed.

#include <chrono>
#include <cstdint>
#include <filesystem>

namespace rhi {

	struct PipelineCacheFileCount {
		uint32_t files = 0;
		uint64_t bytes = 0;
	};
	struct PipelineCacheFileRemoval {
		PipelineCacheFileCount removed;
		PipelineCacheFileCount left;  // in use by a device, here or in another process, or not deletable
	};

	/** @brief Counts every pipeline cache file kept for `path` (OpenPipelineCache's argument), all device configurations' together. Reads the folder. */
	PipelineCacheFileCount MeasurePipelineCacheFiles(const char* path) noexcept;

	/**
	 * @brief Deletes every pipeline cache file kept for `path`, except the sets a device has open. To delete a device's own, close its
	 * cache first (OpenPipelineCache(nullptr)), else it stays.
	 */
	PipelineCacheFileRemoval RemovePipelineCacheFiles(const char* path) noexcept;

	namespace detail {

		/** @brief Holds a set of cache files as in use, from Open to Close or the process's end. */
		class PipelineCacheUse {
		public:
			PipelineCacheUse() = default;
			PipelineCacheUse(const PipelineCacheUse&) = delete;
			PipelineCacheUse& operator=(const PipelineCacheUse&) = delete;
			~PipelineCacheUse() { Close(); }

			/** @brief Marks the set of the cache file `file` as in use and used now. False when its mark cannot be written: the set may then be deleted. */
			bool Open(const char* file) noexcept;
			void Close() noexcept;

		private:
			std::intptr_t handle_ = -1;
		};

		/** @brief Which unused sets a start keeps. */
		struct PipelineCacheKeep {
			// A set older than this against the newest one goes. The newest use of any set stands for now, so time without playing does
			// not count.
			std::chrono::hours unusedFor{ 24 * 30 };
			// Over this in all, the longest unused sets go first.
			uint64_t totalBytes = uint64_t(3) << 30;
			// This many of the most recently used other sets stay whatever the total, for a player who switches between two setups.
			uint32_t newest = 1;
		};

		/**
		 * @brief Deletes the sets of other device configurations that `keep` lets go. `openFile`, the set about to be opened, stays. Call it
		 * before PipelineCacheUse::Open, which renews that set's last use.
		 */
		PipelineCacheFileRemoval TrimPipelineCacheFiles(const char* path, const char* openFile, const PipelineCacheKeep& keep = {}) noexcept;
	}
}
