#pragma once

// The memcheck layer's configuration from its ORG_MEMCHECK* switches, read through the host's lookup (an environment, a
// settings file). The host adds what only it knows: the dump folder when ORG_MEMCHECK_DIR is unset, and Config::fatal.

#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "rhi_memcheck_layer.h"

namespace rhi::memcheck {

	// A switch's value by name; nullopt when unset.
	using SwitchLookup = std::function<std::optional<std::string>(std::string_view name)>;

	namespace detail {
		inline std::string SwitchValue(const SwitchLookup& lookup, std::string_view name) {
			if (!lookup) return {};
			return lookup(name).value_or(std::string());
		}

		inline uint64_t SwitchNumber(const SwitchLookup& lookup, std::string_view name, uint64_t fallback) {
			const std::string value = SwitchValue(lookup, name);
			uint64_t number = 0;
			const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), number);
			return error == std::errc() && end != value.data() ? number : fallback;
		}

		// Comma-separated, items trimmed, empty items dropped.
		inline std::vector<std::string> SwitchList(const SwitchLookup& lookup, std::string_view name) {
			std::vector<std::string> items;
			const std::string value = SwitchValue(lookup, name);
			size_t start = 0;
			while (start <= value.size()) {
				size_t end = value.find(',', start);
				if (end == std::string::npos) end = value.size();
				std::string_view item(value.data() + start, end - start);
				while (!item.empty() && std::isspace(static_cast<unsigned char>(item.front()))) item.remove_prefix(1);
				while (!item.empty() && std::isspace(static_cast<unsigned char>(item.back()))) item.remove_suffix(1);
				if (!item.empty()) items.emplace_back(item);
				start = end + 1;
			}
			return items;
		}
	}

	struct SwitchConfig {
		// Mode::Off when ORG_MEMCHECK is unset or "0", or when it is not a mode (then `error` says so).
		Config config;
		// ORG_MEMCHECK as given, for the host's log line.
		std::string mode;
		// Set when ORG_MEMCHECK is not 0, guards (or 1) or content: memcheck stays off.
		std::string error;
		// Values that were ignored, one plain-language line each. Memcheck still runs.
		std::vector<std::string> warnings;
	};

	// Reads ORG_MEMCHECK (0, guards or 1, content), ORG_MEMCHECK_STOP (collect, first, break), ORG_MEMCHECK_GUARD (bytes, 4096),
	// ORG_MEMCHECK_STRICT and ORG_MEMCHECK_SELFTEST ("1" turns them on), ORG_MEMCHECK_EXCLUDE and ORG_MEMCHECK_RESOURCES (globs),
	// ORG_MEMCHECK_FRAMES ("<from>-<to>") and ORG_MEMCHECK_DIR (Config::dumpDir, left empty when unset).
	inline SwitchConfig ConfigFromSwitches(const SwitchLookup& lookup) {
		SwitchConfig out;
		out.mode = detail::SwitchValue(lookup, "ORG_MEMCHECK");
		if (out.mode.empty() || out.mode == "0") return out;
		Config& config = out.config;
		if (out.mode == "guards" || out.mode == "1") {
			config.mode = Mode::Guards;
		} else if (out.mode == "content") {
			config.mode = Mode::Content;
		} else {
			out.error = "ORG_MEMCHECK='" + out.mode + "' is not 0, guards or content; memcheck is off";
			return out;
		}
		const std::string stop = detail::SwitchValue(lookup, "ORG_MEMCHECK_STOP");
		config.stop = stop == "first" ? Stop::First : stop == "break" ? Stop::Break : Stop::Collect;
		config.guardMargin = detail::SwitchNumber(lookup, "ORG_MEMCHECK_GUARD", 4096);
		config.strictForeign = detail::SwitchValue(lookup, "ORG_MEMCHECK_STRICT") == "1";
		config.selfTest = detail::SwitchValue(lookup, "ORG_MEMCHECK_SELFTEST") == "1";
		config.exclude = detail::SwitchList(lookup, "ORG_MEMCHECK_EXCLUDE");
		config.resources = detail::SwitchList(lookup, "ORG_MEMCHECK_RESOURCES");
		config.dumpDir = detail::SwitchValue(lookup, "ORG_MEMCHECK_DIR");
		// Presents counted from the first one.
		if (const std::string window = detail::SwitchValue(lookup, "ORG_MEMCHECK_FRAMES"); !window.empty()) {
			const size_t dash = window.find('-');
			if (dash == std::string::npos) {
				out.warnings.push_back("ORG_MEMCHECK_FRAMES='" + window + "' is not <from>-<to>; no window");
			} else {
				config.armFrom = std::strtoull(window.substr(0, dash).c_str(), nullptr, 10);
				config.armTo = std::strtoull(window.substr(dash + 1).c_str(), nullptr, 10);
			}
		}
		return out;
	}

} // namespace rhi::memcheck
