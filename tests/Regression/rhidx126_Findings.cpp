// Review 2026-12-26, round 6, area rhidx12: one finding per run, named by the first argument (F1 ... F3). Each run makes its own D3D12
// device, checks a control first and prints CONTROL ok, then OK <id> or BUG <id>. Returns 0: correct, 1: the bug, 2: a control or the
// setup failed, 77: skipped. Nothing here submits work to the GPU: F3 records and closes lists only.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

#include "rhi.h"
#include "rhi_dx12.h"
#include "rhi_interop_dx12.h"

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <string_view>

namespace {
	constexpr int kOk = 0, kBug = 1, kBroken = 2;

	bool Check(rhi::Result result, const char* operation) {
		if (rhi::IsOk(result)) return true;
		std::printf("%s failed: %s\n", operation, rhi::ResultName(result));
		return false;
	}
	int Broken(const char* what) {
		std::printf("CONTROL failed: %s\n", what);
		return kBroken;
	}
	void ControlOk() {
		std::puts("CONTROL ok");
		std::fflush(stdout);
	}
	bool MakeDevice(bool markers, rhi::DevicePtr& out) {
		rhi::DeviceCreateInfo info{};
		info.backend = rhi::Backend::D3D12;
		info.enableCrashMarkers = markers;
		return Check(rhi::CreateD3D12Device(info, out), "CreateD3D12Device");
	}
	bool MakeList(rhi::Device& device, rhi::CommandAllocatorPtr& allocator, rhi::CommandListPtr& list) {
		return Check(device.CreateCommandAllocator(rhi::QueueKind::Graphics, allocator), "CreateCommandAllocator") &&
			Check(device.CreateCommandList(rhi::QueueKind::Graphics, allocator.Get(), list), "CreateCommandList");
	}

	// F1. A shader issue whose source line is not in the file GPU-Reshape names. The session is filled by hand with what the message
	// handlers store, so no GPU-Reshape runtime is needed: the issue list is built by the same code in every build.
	int F1() {
		rhi::DevicePtr devicePtr;
		if (!MakeDevice(false, devicePtr)) return kBroken;
		rhi::Device& device = devicePtr.Get();
		auto& session = static_cast<rhi::Dx12Device*>(device.impl)->debugInstrumentation;
		constexpr uint64_t kShader = 77;
		constexpr uint32_t kFile = 3;
		const auto addIssue = [&](uint64_t sguid, uint32_t line, const char* sourceLine, const char* message) {
			const std::lock_guard lock(session.mutex);
			auto& metadata = session.shaderMetadata[kShader];
			metadata.requested = metadata.resolved = metadata.hasDebugFiles = true;
			metadata.fileUids = { kFile };
			metadata.filePaths = { "review/shader.hlsl" };
			metadata.filePathsByUid[kFile] = "review/shader.hlsl";
			metadata.fileContentsByUid[kFile] = "float a;\nfloat b;\nfloat c;\n";
			auto& mapping = session.shaderSourceMappings[sguid];
			mapping.requested = mapping.resolved = true;
			mapping.shaderGuid = kShader;
			mapping.fileUid = kFile;
			mapping.line = line;  // from 0
			mapping.sourceLine = sourceLine;
			auto& issue = session.pendingShaderIssues.emplace_back();
			issue.severity = rhi::DebugInstrumentationDiagnosticSeverity::Error;
			issue.sguid = sguid;
			issue.message = message;
			session.issuesDirty = true;
		};
		addIssue(11, 1, "float b;", "review: first issue");
		if (device.vt->getDebugInstrumentationIssueCount(&device) != 1) return Broken("an issue whose line is in its file is listed");
		ControlOk();
		std::set_terminate([] {
			std::puts("BUG F1: expected 2 issues listed, got std::terminate (the session's mutex is locked again by its own thread)");
			std::fflush(stdout);
			std::_Exit(kBug);
		});
		addIssue(12, 1, "float notInTheFile;", "review: second issue");
		const uint32_t count = device.vt->getDebugInstrumentationIssueCount(&device);
		if (count != 2) {
			std::printf("BUG F1: expected 2 issues listed, got %u\n", count);
			return kBug;
		}
		std::puts("OK F1");
		return kOk;
	}

	// F2. The typed helper against the query it wraps.
	int F2() {
		rhi::DevicePtr devicePtr;
		if (!MakeDevice(false, devicePtr)) return kBroken;
		rhi::Device& device = devicePtr.Get();
		rhi::QueryPoolPtr pool;
		rhi::QueryPoolDesc desc{};
		desc.type = rhi::QueryType::Timestamp;
		desc.count = 2;
		if (!Check(device.CreateQueryPool(desc, pool), "CreateQueryPool")) return kBroken;
		rhi::D3D12QueryPoolInfo info{};
		if (!rhi::QueryNativeQueryPool(pool.Get(), rhi::RHI_IID_D3D12_QUERY_POOL, &info, sizeof(info)) || !info.queryPool)
			return Broken("QueryNativeQueryPool gives the query heap");
		ControlOk();
		const void* const got = rhi::dx12::get_querypool(pool.Get());
		if (got != info.queryPool) {
			std::printf("BUG F2: expected get_querypool to give %p, got %p\n", info.queryPool, got);
			return kBug;
		}
		std::puts("OK F2");
		return kOk;
	}

	// The native device's references once the RHI device is gone, this function's own not counted.
	bool ReferencesLeft(bool markers, unsigned long& out) {
		ID3D12Device* native = nullptr;
		{
			rhi::DevicePtr devicePtr;
			if (!MakeDevice(markers, devicePtr)) return false;
			rhi::Device& device = devicePtr.Get();
			native = rhi::dx12::get_device(device);
			if (!native) return false;
			native->AddRef();
			rhi::CommandAllocatorPtr allocator;
			rhi::CommandListPtr list;
			if (!MakeList(device, allocator, list) || !Check(list->EndChecked(), "CommandList::End")) {
				native->Release();
				return false;
			}
		}
		out = native->Release();
		return true;
	}

	// F3. A destroyed device lets go of its native device, with crash markers as without.
	int F3() {
		unsigned long left = 0;
		if (!ReferencesLeft(false, left)) return Broken("a device without markers and its list are made");
		if (left != 0) return Broken("without markers nothing holds the native device after the RHI device is destroyed");
		ControlOk();
		if (!ReferencesLeft(true, left)) return Broken("a device with markers and its list are made");
		if (left != 0) {
			std::printf("BUG F3: expected 0 references to the native device after its RHI device is destroyed, got %lu\n", left);
			return kBug;
		}
		std::puts("OK F3");
		return kOk;
	}
}

int main(int argc, char** argv) {
	const std::string_view id = argc > 1 ? argv[1] : "";
	if (id == "F1") return F1();
	if (id == "F2") return F2();
	if (id == "F3") return F3();
	std::puts("usage: rhidx126_Findings F1|F2|F3");
	return kBroken;
}
