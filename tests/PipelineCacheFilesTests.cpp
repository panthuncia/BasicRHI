// Which pipeline cache files a start keeps, what "remove all" takes, and that files in use, links and foreign names stay. No GPU.

#include "rhi_pipeline_cache_files.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

namespace {
	namespace fs = std::filesystem;
	using namespace std::chrono_literals;

	int g_failures = 0;
	void Expect(bool condition, const char* what) {
		if (condition) return;
		++g_failures;
		std::fprintf(stderr, "FAILED: %s\n", what);
	}

	struct Folder {
		fs::path root;
		explicit Folder(const char* name) : root(fs::temp_directory_path() / (std::string("BasicRHIPipelineCacheFilesTests_") + name)) {
			fs::remove_all(root);
			fs::create_directories(root / "cache");
		}
		~Folder() {
			std::error_code error;
			fs::remove_all(root, error);
		}
		fs::path At(const std::string& name) const { return root / "cache" / name; }
		std::string Path() const { return At("pipelines.bin").string(); }
		void Write(const std::string& name, size_t bytes, std::chrono::hours age) const {
			std::ofstream(At(name), std::ios::binary) << std::string(bytes, 'x');
			fs::last_write_time(At(name), fs::file_time_type::clock::now() - age);
		}
		bool Has(const std::string& name) const { return fs::exists(fs::symlink_status(At(name))); }
	};
	std::string Device(char digit) { return "pipelines.dev" + std::string(16, digit) + ".bin"; }

	void TrimsByAge() {
		const Folder folder("age");
		folder.Write(Device('a'), 10, 1h);
		folder.Write(Device('b'), 10, 24h * 10);
		folder.Write(Device('c'), 10, 24h * 40);
		folder.Write(Device('c') + ".identifiers", 10, 24h * 40);
		folder.Write(Device('c') + ".binaries.tmp", 10, 24h * 40);
		// Old files whose set was used a day ago: the mark's time counts.
		folder.Write(Device('d'), 10, 24h * 90);
		folder.Write(Device('d') + ".used", 0, 24h);
		const auto result = rhi::detail::TrimPipelineCacheFiles(folder.Path().c_str(), folder.At(Device('a')).string().c_str());
		Expect(result.removed.files == 3 && result.removed.bytes == 30 && result.left.files == 0, "an old set goes with its side files");
		Expect(!folder.Has(Device('c')) && !folder.Has(Device('c') + ".identifiers") && !folder.Has(Device('c') + ".used"), "nothing of the old set stays");
		Expect(folder.Has(Device('a')) && folder.Has(Device('b')) && folder.Has(Device('d')), "recently used sets stay");
	}

	void TimeWithoutPlayingDoesNotCount() {
		const Folder folder("pause");
		folder.Write(Device('a'), 10, 24h * 200);
		folder.Write(Device('b'), 10, 24h * 205);
		folder.Write(Device('c'), 10, 24h * 300);
		rhi::detail::TrimPipelineCacheFiles(folder.Path().c_str(), folder.At(Device('a')).string().c_str());
		Expect(folder.Has(Device('a')) && folder.Has(Device('b')) && !folder.Has(Device('c')), "age counts from the last use of any set");
	}

	void FutureTimesDoNotAgeOthers() {
		const Folder folder("future");
		folder.Write(Device('a'), 10, -24h * 400);
		folder.Write(Device('b'), 10, 24h);
		rhi::detail::TrimPipelineCacheFiles(folder.Path().c_str(), folder.At(Device('a')).string().c_str());
		Expect(folder.Has(Device('b')), "a time in the future does not make the others old");
	}

	void TrimsBySize() {
		const Folder folder("size");
		folder.Write(Device('a'), 100, 0h);
		folder.Write(Device('b'), 100, 2h);
		folder.Write(Device('c'), 100, 3h);
		folder.Write(Device('d'), 100, 4h);
		rhi::detail::PipelineCacheKeep keep;
		keep.totalBytes = 300;
		rhi::detail::TrimPipelineCacheFiles(folder.Path().c_str(), folder.At(Device('a')).string().c_str(), keep);
		Expect(folder.Has(Device('b')) && folder.Has(Device('c')) && !folder.Has(Device('d')), "over the total, the longest unused goes first");
		keep.totalBytes = 1;
		rhi::detail::TrimPipelineCacheFiles(folder.Path().c_str(), folder.At(Device('a')).string().c_str(), keep);
		Expect(folder.Has(Device('a')) && folder.Has(Device('b')) && !folder.Has(Device('c')), "the open set and the newest other one always stay");
	}

	void KeepsFilesInUse() {
		const Folder folder("use");
		folder.Write(Device('a'), 10, 0h);
		folder.Write(Device('b'), 10, 24h * 90);
		rhi::detail::PipelineCacheUse first, second;
		Expect(first.Open(folder.At(Device('b')).string().c_str()) && second.Open(folder.At(Device('b')).string().c_str()), "two devices share a set");
		first.Close();
		fs::last_write_time(folder.At(Device('b') + ".used"), fs::file_time_type::clock::now() - 24h * 90);
		auto result = rhi::detail::TrimPipelineCacheFiles(folder.Path().c_str(), folder.At(Device('a')).string().c_str());
		Expect(folder.Has(Device('b')) && result.left.files == 1 && result.removed.files == 0, "a set in use stays, however old");
		result = rhi::RemovePipelineCacheFiles(folder.Path().c_str());
		Expect(!folder.Has(Device('a')) && folder.Has(Device('b')) && result.removed.files == 1 && result.left.files == 1, "remove all leaves a set in use");
		second.Close();
		rhi::RemovePipelineCacheFiles(folder.Path().c_str());
		Expect(!folder.Has(Device('b')) && !folder.Has(Device('b') + ".used"), "a closed set goes, with its mark");
		Expect(first.Open(folder.At(Device('b')).string().c_str()), "a removed set can be opened again");
	}

	void TouchesOnlyItsOwnNames() {
		const Folder folder("names");
		const std::string foreign[]{ "pipelines-other.bin", "pipelines.dev12.bin", "pipelines.dev" + std::string(16, 'G') + ".bin", "pipelines.dev" + std::string(16, 'C') + ".bin",
			Device('a') + ".backup", "x" + Device('a'), "pipelines.txt", "index.a" };
		for (const auto& name : foreign) folder.Write(name, 10, 24h * 90);
		fs::create_directories(folder.At(Device('e')));
		folder.Write("pipelines.bin", 5, 0h);
		folder.Write("pipelines.bin.identifiers", 5, 0h);
		folder.Write(Device('a'), 10, 0h);
		folder.Write(Device('a') + ".used", 0, 0h);
		const auto count = rhi::MeasurePipelineCacheFiles(folder.Path().c_str());
		Expect(count.files == 3 && count.bytes == 20, "every own file is counted, the marks and other files are not");
		const auto result = rhi::RemovePipelineCacheFiles(folder.Path().c_str());
		Expect(result.removed.files == 3 && result.left.files == 0, "remove all takes every own file");
		for (const auto& name : foreign) Expect(folder.Has(name), name.c_str());
		Expect(folder.Has(Device('e')), "a folder with such a name stays");
	}

	void DoesNotFollowLinks() {
		const Folder folder("links");
		std::ofstream(folder.root / "outside.bin") << "keep";
		std::error_code error;
		fs::create_symlink(folder.root / "outside.bin", folder.At(Device('a')), error);
		if (error) {
			std::printf("links: not tested (this user may not make symbolic links)\n");
			return;
		}
		fs::create_symlink(folder.root / "outside.bin", folder.At(Device('b') + ".used"), error);
		folder.Write(Device('b'), 10, 0h);
		Expect(rhi::MeasurePipelineCacheFiles(folder.Path().c_str()).files == 1, "a link is not counted");
		rhi::RemovePipelineCacheFiles(folder.Path().c_str());
		std::string text;
		std::ifstream(folder.root / "outside.bin") >> text;
		Expect(text == "keep" && folder.Has(Device('a')), "a link and what it names stay");
	}

#ifdef _WIN32
	// A mapped cache file can be replaced and deleted, and its view keeps the old bytes.
	void MappedFileIsReplaceable() {
		const Folder folder("mapped");
		const std::string path = folder.Path();
		rhi::detail::PipelineCacheIdentity identity{};
		identity.vendorId = 7;
		const std::string first(300000, 'a'), second(200000, 'b');
		rhi::detail::PipelineCacheFileView view;
		Expect(view.Open(path.c_str(), identity) == rhi::PipelineCacheLoadResult::Empty && view.empty(), "no file gives an empty view");
		const auto save = [&](const std::string& bytes) {
			return rhi::detail::WritePipelineCacheFile(path.c_str(), identity, bytes.data(), bytes.size()) == rhi::Result::Ok;
		};
		const auto holds = [](const rhi::detail::PipelineCacheFileView& a, const std::string& bytes) {
			return a.size() == bytes.size() && std::memcmp(a.data(), bytes.data(), bytes.size()) == 0;
		};
		Expect(save(first) && view.Open(path.c_str(), identity) == rhi::PipelineCacheLoadResult::Loaded && holds(view, first), "the view has the payload");
		Expect(save(second) && save(second), "a mapped file can be replaced, more than once");
		Expect(holds(view, first), "the view keeps the bytes it was opened on");
		rhi::detail::PipelineCacheFileView newer;
		Expect(newer.Open(path.c_str(), identity) == rhi::PipelineCacheLoadResult::Loaded && holds(newer, second), "a new view has the new bytes");
		rhi::detail::PipelineCacheFileView moved = std::move(newer);
		Expect(newer.empty() && holds(moved, second), "a moved view takes the bytes along");
		const auto removed = rhi::RemovePipelineCacheFiles(path.c_str());
		Expect(removed.left.files == 0 && !fs::exists(path) && holds(moved, second), "a mapped file can be deleted");
		Expect(save(first), "and written again");
		auto other = identity;
		other.driverVersion = 1;
		Expect(view.Open(path.c_str(), other) == rhi::PipelineCacheLoadResult::Stale && view.empty(), "another driver's file is stale");
		{
			std::fstream file(folder.At("pipelines.bin"), std::ios::in | std::ios::out | std::ios::binary);
			file.seekp(-1, std::ios::end);
			file.put('x');
		}
		Expect(view.Open(path.c_str(), identity) == rhi::PipelineCacheLoadResult::Corrupt && view.empty(), "a damaged file is refused");
	}
#endif

	void ToleratesNoFolder() {
		Expect(rhi::MeasurePipelineCacheFiles(nullptr).files == 0 && rhi::MeasurePipelineCacheFiles("").files == 0, "no path has no files");
		const auto missing = (fs::temp_directory_path() / "BasicRHIPipelineCacheFilesTests_none" / "pipelines.bin").string();
		Expect(rhi::MeasurePipelineCacheFiles(missing.c_str()).files == 0 && rhi::RemovePipelineCacheFiles(missing.c_str()).removed.files == 0, "a missing folder has no files");
	}
}

int main() {
	TrimsByAge();
	TimeWithoutPlayingDoesNotCount();
	FutureTimesDoNotAgeOthers();
	TrimsBySize();
	KeepsFilesInUse();
	TouchesOnlyItsOwnNames();
	DoesNotFollowLinks();
	ToleratesNoFolder();
	if (g_failures == 0) std::printf("BasicRHIPipelineCacheFilesTests: passed\n");
	return g_failures == 0 ? 0 : 1;
}
