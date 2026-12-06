#pragma once

#include <array>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace Streaming {
constexpr size_t PacketLimit = 8192;
using Json = nlohmann::json;
// Remembers which unknown packet types were already reported, so each is logged once.
class UnknownTypeLog {
public:
	// True the first time `type` is seen. Past a small cap of distinct types nothing is reported.
	[[nodiscard]] bool First(std::string_view type) {
		for (const auto& seen: m_seen)
			if (seen == type) return false;
		if (m_seen.size() >= 16) return false;
		m_seen.emplace_back(type);
		return true;
	}

private:
	std::vector<std::string> m_seen;
};
} // namespace Streaming
