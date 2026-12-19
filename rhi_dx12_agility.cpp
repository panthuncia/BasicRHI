#include "rhi_dx12_agility.h"

#include <Windows.h>
#include <directx/d3d12.h>
#include <format>

namespace rhi::dx12 {

	namespace {
		// From d3d12.h, spelled out so no GUID library is needed.
		constexpr GUID kClsidSdkConfiguration = { 0x7cda6aca, 0xa03e, 0x49c8, { 0x94, 0x58, 0x03, 0x34, 0xd2, 0x0e, 0x07, 0xce } };
		constexpr GUID kIidDeviceFactory = { 0x61f307d3, 0xd34e, 0x4e7c, { 0x83, 0x74, 0x3b, 0xa4, 0xde, 0x23, 0xcc, 0xcb } };
	}

	void* LoadAgilityFactory(uint32_t sdkVersion, const std::filesystem::path& directory, std::string& reason) {
		std::error_code error;
		const std::filesystem::path absolute = std::filesystem::absolute(directory, error);
		// UTF-8, for the runtime and the messages: path::string() throws on a name the ANSI code page cannot hold.
		const std::u8string utf8 = absolute.u8string();
		const std::string folder(utf8.begin(), utf8.end());
		if (error || !std::filesystem::exists(absolute / "D3D12Core.dll", error)) {
			reason = std::format("{} has no D3D12Core.dll", folder);
			return nullptr;
		}
		using GetInterface = HRESULT(WINAPI*)(REFCLSID, REFIID, void**);
		const HMODULE d3d12 = ::LoadLibraryW(L"d3d12.dll");
		const auto getInterface = d3d12 ? reinterpret_cast<GetInterface>(::GetProcAddress(d3d12, "D3D12GetInterface")) : nullptr;
		if (!getInterface) {
			reason = "the system's d3d12.dll has no D3D12GetInterface, so it cannot load an Agility SDK";
			return nullptr;
		}
		ID3D12SDKConfiguration1* configuration = nullptr;
		HRESULT hr = getInterface(kClsidSdkConfiguration, __uuidof(ID3D12SDKConfiguration1), reinterpret_cast<void**>(&configuration));
		if (FAILED(hr) || !configuration) {
			reason = std::format("the system's D3D12 runtime has no ID3D12SDKConfiguration1 (hr {:#010x}), so it is too old for an Agility SDK in a plugin",
				static_cast<uint32_t>(hr));
			return nullptr;
		}
		// CreateDeviceFactory reads the path as UTF-8 and expects a trailing separator.
		const std::string path = folder + "\\";
		void* factory = nullptr;
		hr = configuration->CreateDeviceFactory(sdkVersion, path.c_str(), kIidDeviceFactory, &factory);
		configuration->Release();
		if (FAILED(hr) || !factory) {
			reason = std::format("the Agility SDK {} in {} could not be loaded (hr {:#010x}). Its D3D12Core.dll must be that version.", sdkVersion,
				folder, static_cast<uint32_t>(hr));
			return nullptr;
		}
		reason.clear();
		return factory;
	}

} // namespace rhi::dx12
