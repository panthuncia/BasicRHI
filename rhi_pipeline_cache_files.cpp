#include "rhi_pipeline_cache_files.h"
#include "rhi_pipeline_cache.h"

#include <algorithm>
#include <map>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#ifdef _WIN32
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	ifndef WIN32_LEAN_AND_MEAN
#		define WIN32_LEAN_AND_MEAN
#	endif
#	include <Windows.h>
#else
#	include <fcntl.h>
#	include <sys/file.h>
#	include <sys/stat.h>
#	include <unistd.h>
#endif

namespace rhi {
	namespace {
		using FileTime = std::filesystem::file_time_type;

		constexpr std::u8string_view kUsedSuffix = u8".used";

		struct File {
			std::filesystem::path path;
			uint64_t bytes = 0;
		};
		/** The files of one device configuration, or of the path itself. */
		struct FileSet {
			std::filesystem::path base;  // the cache file's path, whether it exists or not
			std::vector<File> files;     // without the .used file
			uint64_t bytes = 0;
			FileTime lastUse = (FileTime::min)();
		};
		using FileSets = std::map<std::u8string, FileSet>;  // by the cache file's name

		std::filesystem::path MarkOf(const std::filesystem::path& base) {
			std::filesystem::path mark = base;
			mark += kUsedSuffix;
			return mark;
		}

		/** The cache file's name in `name`, which may be one of its side files. Empty when the name is not ours. */
		std::u8string_view CacheNameOf(std::u8string_view name, std::u8string_view stem, std::u8string_view extension) {
			if (!name.ends_with(kUsedSuffix)) {
				if (name.ends_with(u8".tmp") || name.ends_with(u8".old")) name.remove_suffix(4);
				for (const std::u8string_view store : { std::u8string_view(u8".binaries"), std::u8string_view(u8".identifiers") }) {
					if (name.ends_with(store)) {
						name.remove_suffix(store.size());
						break;
					}
				}
			} else {
				name.remove_suffix(kUsedSuffix.size());
			}
			if (name.size() < stem.size() + extension.size() || !name.starts_with(stem) || !name.ends_with(extension)) {
				return {};
			}
			const std::u8string_view middle = name.substr(stem.size(), name.size() - stem.size() - extension.size());
			if (middle.empty()) {
				return name;
			}
			constexpr std::u8string_view kDevice = u8".dev";
			const bool device = middle.size() == kDevice.size() + 16 && middle.starts_with(kDevice) &&
				std::ranges::all_of(middle.substr(kDevice.size()), [](char8_t c) { return (c >= u8'0' && c <= u8'9') || (c >= u8'a' && c <= u8'f'); });
			return device ? name : std::u8string_view{};
		}

		FileSets FindFileSets(const char* path) {
			FileSets sets;
			if (!path || !*path) {
				return sets;
			}
			const std::filesystem::path base = detail::PipelineCachePath(path);
			const std::u8string stem = base.stem().u8string(), extension = base.extension().u8string();
			if (stem.empty() || extension.empty()) {
				return sets;
			}
			const std::filesystem::path folder = base.has_parent_path() ? base.parent_path() : std::filesystem::path(".");
			std::error_code error;
			for (std::filesystem::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
				const std::u8string name = it->path().filename().u8string();
				const std::u8string_view cacheName = CacheNameOf(name, stem, extension);
				if (cacheName.empty()) continue;
				// Of the entry itself: a link is not a regular file here.
				std::error_code fileError;
				if (it->symlink_status(fileError).type() != std::filesystem::file_type::regular || fileError) continue;
				auto& set = sets[std::u8string(cacheName)];
				if (set.base.empty()) set.base = folder / std::filesystem::path(std::u8string(cacheName));
				if (const FileTime time = std::filesystem::last_write_time(it->path(), fileError); !fileError) {
					set.lastUse = (std::max)(set.lastUse, time);
				}
				if (name.ends_with(kUsedSuffix)) continue;
				const uintmax_t bytes = std::filesystem::file_size(it->path(), fileError);
				set.files.push_back({ it->path(), fileError ? 0 : static_cast<uint64_t>(bytes) });
				set.bytes += set.files.back().bytes;
			}
			return sets;
		}

		/** Holds a set's mark alone, so no device can open the set. Fails while one has it open. */
		class ExclusiveMark {
		public:
			explicit ExclusiveMark(const std::filesystem::path& mark) noexcept {
#ifdef _WIN32
				handle_ = CreateFileW(mark.c_str(), GENERIC_READ, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
				held_ = handle_ != INVALID_HANDLE_VALUE;
#else
				file_ = ::open(mark.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
				held_ = file_ >= 0 && ::flock(file_, LOCK_EX | LOCK_NB) == 0;
#endif
			}
			ExclusiveMark(const ExclusiveMark&) = delete;
			ExclusiveMark& operator=(const ExclusiveMark&) = delete;
			~ExclusiveMark() {
#ifdef _WIN32
				if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#else
				if (file_ >= 0) ::close(file_);
#endif
			}
			bool Held() const noexcept { return held_; }

		private:
#ifdef _WIN32
			HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
			int file_ = -1;
#endif
			bool held_ = false;
		};

		void Add(PipelineCacheFileCount& count, uint64_t bytes) noexcept {
			++count.files;
			count.bytes += bytes;
		}

		void RemoveFileSet(const FileSet& set, PipelineCacheFileRemoval& result) {
			const std::filesystem::path mark = MarkOf(set.base);
			{
				const ExclusiveMark alone(mark);
				if (!alone.Held()) {
					for (const File& file : set.files) Add(result.left, file.bytes);
					return;
				}
				for (const File& file : set.files) {
					std::error_code error;
					// remove() deletes a link itself, so a file replaced by one since the search is not followed either.
					const bool gone = std::filesystem::remove(file.path, error) || !error;
					Add(gone ? result.removed : result.left, file.bytes);
				}
			}
			// A device that opened the set since holds the mark, and this fails.
			std::error_code error;
			std::filesystem::remove(mark, error);
		}
	}

	PipelineCacheFileCount MeasurePipelineCacheFiles(const char* path) noexcept {
		PipelineCacheFileCount count;
		try {
			for (const auto& [name, set] : FindFileSets(path)) {
				for (const File& file : set.files) Add(count, file.bytes);
			}
		} catch (...) {
		}
		return count;
	}

	PipelineCacheFileRemoval RemovePipelineCacheFiles(const char* path) noexcept {
		PipelineCacheFileRemoval result;
		try {
			for (const auto& [name, set] : FindFileSets(path)) RemoveFileSet(set, result);
		} catch (...) {
		}
		return result;
	}

	namespace detail {
		bool PipelineCacheUse::Open(const char* file) noexcept {
			Close();
			if (!file || !*file) {
				return false;
			}
			try {
				const std::filesystem::path mark = MarkOf(PipelineCachePath(file));
				std::error_code error;
				if (mark.has_parent_path()) std::filesystem::create_directories(mark.parent_path(), error);
#ifdef _WIN32
				// Shared with other devices on the same set, and not with ExclusiveMark.
				const HANDLE handle = CreateFileW(mark.c_str(), GENERIC_READ | FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
					FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
				if (handle == INVALID_HANDLE_VALUE) {
					return false;
				}
				FILETIME now{};
				GetSystemTimeAsFileTime(&now);
				(void)SetFileTime(handle, nullptr, nullptr, &now);
				handle_ = reinterpret_cast<std::intptr_t>(handle);
#else
				const int handle = ::open(mark.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0644);
				if (handle < 0) {
					return false;
				}
				if (::flock(handle, LOCK_SH | LOCK_NB) != 0) {
					::close(handle);
					return false;
				}
				(void)::futimens(handle, nullptr);
				handle_ = handle;
#endif
				return true;
			} catch (...) {
				return false;
			}
		}

		void PipelineCacheUse::Close() noexcept {
			if (handle_ == -1) {
				return;
			}
#ifdef _WIN32
			CloseHandle(reinterpret_cast<HANDLE>(handle_));
#else
			::close(static_cast<int>(handle_));
#endif
			handle_ = -1;
		}

#ifdef _WIN32
		PipelineCacheFileView& PipelineCacheFileView::operator=(PipelineCacheFileView&& other) noexcept {
			if (this != &other) {
				Close();
				view_ = std::exchange(other.view_, nullptr);
				payload_ = std::exchange(other.payload_, nullptr);
				bytes_ = std::exchange(other.bytes_, 0);
			}
			return *this;
		}

		PipelineCacheLoadResult PipelineCacheFileView::Open(const char* utf8Path, const PipelineCacheIdentity& identity) noexcept {
			Close();
			// The view keeps the file's bytes on its own, so both handles close here.
			struct Handle {
				HANDLE value = nullptr;
				~Handle() {
					if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
				}
			};
			try {
				const std::filesystem::path path = PipelineCachePath(utf8Path);
				const Handle file{ CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
					FILE_ATTRIBUTE_NORMAL, nullptr) };
				if (file.value == INVALID_HANDLE_VALUE) {
					const DWORD error = GetLastError();
					return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? PipelineCacheLoadResult::Empty : PipelineCacheLoadResult::Corrupt;
				}
				LARGE_INTEGER size{};
				if (!GetFileSizeEx(file.value, &size) || size.QuadPart < static_cast<LONGLONG>(sizeof(PipelineCacheFileHeader))) {
					return PipelineCacheLoadResult::Corrupt;
				}
				const Handle section{ CreateFileMappingW(file.value, nullptr, PAGE_READONLY, 0, 0, nullptr) };
				view_ = section.value ? MapViewOfFile(section.value, FILE_MAP_READ, 0, 0, 0) : nullptr;
				if (!view_) {
					return PipelineCacheLoadResult::Corrupt;
				}
				PipelineCacheFileHeader header{};
				std::memcpy(&header, view_, sizeof(header));
				PipelineCacheLoadResult result = CheckPipelineCacheHeader(header, static_cast<uint64_t>(size.QuadPart), identity);
				if (result == PipelineCacheLoadResult::Loaded) {
					payload_ = static_cast<const uint8_t*>(view_) + sizeof(header);
					bytes_ = static_cast<size_t>(header.payloadBytes);
					if (PipelineCachePayloadHash(payload_, bytes_) != header.payloadHash) {
						result = PipelineCacheLoadResult::Corrupt;
					}
				}
				if (result != PipelineCacheLoadResult::Loaded) {
					Close();
				}
				return result;
			}
			catch (...) {
				Close();
				return PipelineCacheLoadResult::Corrupt;
			}
		}

		void PipelineCacheFileView::Close() noexcept {
			if (view_) {
				UnmapViewOfFile(view_);
			}
			view_ = nullptr;
			payload_ = nullptr;
			bytes_ = 0;
		}
#endif

		PipelineCacheFileRemoval TrimPipelineCacheFiles(const char* path, const char* openFile, const PipelineCacheKeep& keep) noexcept {
			PipelineCacheFileRemoval result;
			try {
				const FileSets sets = FindFileSets(path);
				const std::u8string open = PipelineCachePath(openFile).filename().u8string();
				const std::u8string own = PipelineCachePath(path).filename().u8string();
				uint64_t total = 0;
				FileTime newest = (FileTime::min)();
				std::vector<const FileSet*> others;
				for (const auto& [name, set] : sets) {
					total += set.bytes;
					newest = (std::max)(newest, set.lastUse);
					if (name != open && name != own) others.push_back(&set);
				}
				// A time in the future, from a clock that was wrong, must not make the others look old.
				newest = (std::min)(newest, FileTime::clock::now());
				std::ranges::stable_sort(others, [](const FileSet* a, const FileSet* b) { return a->lastUse > b->lastUse; });
				for (size_t index = others.size(); index-- > 0;) {
					const FileSet& set = *others[index];
					if (set.lastUse >= newest - keep.unusedFor && (total <= keep.totalBytes || index < keep.newest)) continue;
					const uint64_t before = result.removed.bytes;
					RemoveFileSet(set, result);
					total -= result.removed.bytes - before;
				}
			} catch (...) {
			}
			return result;
		}
	}
}
