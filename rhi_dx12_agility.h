#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace rhi::dx12 {

	// Loads an Agility SDK's D3D12 runtime as a device factory, for DeviceCreateInfo::d3d12DeviceFactory.
	// Only an executable can export D3D12SDKVersion, so a DLL host (a plugin) reaches the SDK through the system runtime's
	// ID3D12SDKConfiguration1 instead. `directory` holds the SDK's D3D12Core.dll; `sdkVersion` is that DLL's D3D12SDKVersion.
	// Returns an IUnknown* the caller owns (one reference: Release it once the device is made), or null with `reason` set to a
	// plain-language cause. Null on a build without the D3D12 backend.
	void* LoadAgilityFactory(uint32_t sdkVersion, const std::filesystem::path& directory, std::string& reason);

} // namespace rhi::dx12
