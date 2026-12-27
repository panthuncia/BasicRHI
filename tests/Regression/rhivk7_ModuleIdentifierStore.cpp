// Review 2026-12-26, round 7, area rhivk, finding rhivk-F1: the module identifier store (VK_EXT_shader_module_identifier).
// CreateVulkanDevice enables the extension, but records the feature as enabled only when the caller passes a device create hook.
// Without one the store never opens, so every start lowers every module again.
// Makes two Vulkan devices one after the other on the descriptor-buffer model, builds one compute pipeline on each and saves the
// pipeline cache. The store's file ("*.identifiers") must be there both times. Nothing is submitted.
// Control: a device made with a hook that changes nothing, which has the feature recorded, writes the file.
// Exit codes: 0 pass, 1 the bug is there, 2 a control or the setup failed, 77 no such device.
#include "rhi.h"
#include "rhi_interop_vulkan.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {
	constexpr int kPass = 0;
	constexpr int kBug = 1;
	constexpr int kBroken = 2;
	constexpr int kSkip = 77;

	void SetEnvironment(const char* name, const char* value) {
#ifdef _WIN32
		_putenv_s(name, value);
#else
		if (*value) setenv(name, value, 1);
		else unsetenv(name);
#endif
	}

	int Broken(const char* what) {
		std::printf("CONTROL failed: %s\n", what);
		return kBroken;
	}

	std::vector<uint8_t> ReadBytes(const std::filesystem::path& path) {
		std::ifstream file(path, std::ios::binary | std::ios::ate);
		if (!file) return {};
		std::vector<uint8_t> bytes(static_cast<size_t>(file.tellg()));
		file.seekg(0);
		file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
		return bytes;
	}

	// Changes nothing; notes whether BasicRHI asked for the extension.
	bool NoteExtension(void* user, void*, void*, void* createInfo) {
		const auto* info = static_cast<const VkDeviceCreateInfo*>(createInfo);
		for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
			if (std::strcmp(info->ppEnabledExtensionNames[i], VK_EXT_SHADER_MODULE_IDENTIFIER_EXTENSION_NAME) == 0) *static_cast<bool*>(user) = true;
		}
		return true;
	}

	bool HasIdentifierFile(const std::filesystem::path& folder) {
		std::error_code error;
		for (const auto& entry : std::filesystem::directory_iterator(folder, error)) {
			if (entry.path().extension() == ".identifiers") return true;
		}
		return false;
	}

	// A device with its cache in `folder`, one compute pipeline, and a save. kPass when all of it worked.
	int SaveOnePipeline(const std::filesystem::path& folder, const std::vector<uint8_t>& shader, const rhi::DeviceCreateInfo::VulkanCreateHooks* hooks) {
		std::error_code error;
		std::filesystem::remove_all(folder, error);
		std::filesystem::create_directories(folder, error);
		const std::string cachePath = (folder / "pipelines.bin").string();
		rhi::DeviceCreateInfo createInfo{};
		createInfo.backend = rhi::Backend::Vulkan;
		createInfo.enableDebug = false;  // the store is off under the validation layer
		createInfo.pipelineCachePath = cachePath.c_str();
		createInfo.vulkanCreateHooks = hooks;
		rhi::DevicePtr device;
		if (rhi::Failed(rhi::CreateVulkanDevice(createInfo, device)) || !device) {
			std::printf("no Vulkan device, skipped\n");
			return kSkip;
		}
		if (rhi::vulkan::GetBindingModel(device.Get()) != rhi::vulkan::BindingModel_DescriptorBuffer) {
			std::printf("the device has no descriptor-buffer model, skipped\n");
			return kSkip;
		}
		rhi::PipelineLayoutPtr layout;
		if (rhi::Failed(device->CreatePipelineLayout(rhi::PipelineLayoutDesc{ .ranges = {}, .pushConstants = {}, .staticSamplers = {}, .flags = rhi::PF_None }, layout)))
			return Broken("CreatePipelineLayout");
		rhi::SubobjLayout subobjLayout{ layout->GetHandle() };
		rhi::SubobjShader compute{ rhi::ShaderStage::Compute, rhi::ShaderBinary{ shader.data(), static_cast<uint32_t>(shader.size()) }, "CSMain" };
		const rhi::PipelineStreamItem items[] = { rhi::Make(subobjLayout), rhi::Make(compute) };
		rhi::PipelinePtr pipeline;
		if (rhi::Failed(device->CreatePipeline(items, static_cast<uint32_t>(std::size(items)), pipeline))) return Broken("CreatePipeline");
		if (rhi::Failed(device->SavePipelineCache())) return Broken("SavePipelineCache");
		return kPass;
	}

	int Run(const std::filesystem::path& root) {
		const std::vector<uint8_t> shader = ReadBytes(std::filesystem::path(REGRESSION7_RHIVK_SPIRV_DIR) / "CSMain.spv");
		if (shader.empty()) return Broken("the compute shader loads");

		bool extensionEnabled = false;
		rhi::DeviceCreateInfo::VulkanCreateHooks hooks{};
		hooks.user = &extensionEnabled;
		hooks.device = &NoteExtension;
		if (const int result = SaveOnePipeline(root / "hook", shader, &hooks); result != kPass) return result;
		if (!extensionEnabled) {
			std::printf("the device has no VK_EXT_shader_module_identifier, skipped\n");
			return kSkip;
		}
		if (!HasIdentifierFile(root / "hook")) return Broken("a device made with a create hook writes the identifier file");
		std::printf("CONTROL ok\n");

		if (const int result = SaveOnePipeline(root / "plain", shader, nullptr); result != kPass) return result == kSkip ? Broken("the second device") : result;
		if (!HasIdentifierFile(root / "plain")) {
			std::printf("BUG rhivk-F1: expected an .identifiers file from a device made without a create hook, got none\n");
			return kBug;
		}
		std::printf("ok\n");
		return kPass;
	}
}

int main() {
	SetEnvironment("BASICRHI_VK_BINDING", "buffer");
	SetEnvironment("BASICRHI_VK_PIPELINE_BINARY", "0");  // the binary store takes the identifier store's place
	SetEnvironment("BASICRHI_VK_MODULE_IDENTIFIERS", "");
	SetEnvironment("BASICRHI_VK_DUMP_LOWERED", "");
	const std::filesystem::path root = std::filesystem::temp_directory_path() / "Regression_rhivk7_ModuleIdentifierStore";
	const int result = Run(root);
	std::error_code error;
	std::filesystem::remove_all(root, error);
	return result;
}
